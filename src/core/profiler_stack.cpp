#include "profiler_stack.h"
#include "profiler.h"
#include "log.h"

#include <dbghelp.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>

namespace {

constexpr unsigned kStackBytes = 4096;
constexpr unsigned kMaxSamples = 1024;
constexpr DWORD kSampleIntervalMs = 2;
constexpr uint32_t kGameThresholdMs = 6;
constexpr unsigned kMaxFrames = 10;

struct StackSample {
	CONTEXT registers;
	uint64_t frameId;
	int64_t ageTicks;
	DWORD bytesRead;
	DWORD stack[kStackBytes / sizeof(DWORD)];
};

std::unique_ptr<StackSample[]> g_stacks;
unsigned g_sampleCount = 0;
unsigned g_overwritten = 0;
unsigned g_suspends = 0;
unsigned g_slowCaptures = 0;
int64_t g_maxCaptureTicks = 0;
int64_t g_totalCaptureTicks = 0;
int64_t g_frequency = 0;
DWORD g_durationMs = 0;
volatile LONG g_gameThreadId = 0;
alignas(8) volatile LONG64 g_gameFrame = 0;
alignas(8) volatile LONG64 g_gameFrameQpc = 0;
ULONG_PTR g_stackLow = 0;
ULONG_PTR g_stackHigh = 0;
HANDLE g_gameThread = nullptr;
HANDLE g_stop = nullptr;
HANDLE g_worker = nullptr;
HANDLE g_timer = nullptr;

bool Capture(StackSample &sample, uint64_t frameId, int64_t frameQpc)
{
	const int64_t start = ProfQpcNow();
	const DWORD previous = SuspendThread(g_gameThread);
	if (previous == DWORD(-1)) return false;

	// Only copy the context and committed stack bytes while the game thread is suspended.
	// Loading images, decoding the stack and writing the log all happen after ResumeThread.
	bool readable = false;
	sample.bytesRead = 0;
	if (previous == 0 && InterlockedCompareExchange64(&g_gameFrameQpc, 0, 0) == frameQpc &&
	    static_cast<uint64_t>(InterlockedCompareExchange64(&g_gameFrame, 0, 0)) == frameId) {
		sample.registers.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		if (GetThreadContext(g_gameThread, &sample.registers)) {
			const ULONG_PTR sp = sample.registers.Esp;
			if (sp >= g_stackLow && sp < g_stackHigh) {
				SIZE_T read = 0;
				const SIZE_T length = (std::min)(g_stackHigh - sp, static_cast<ULONG_PTR>(sizeof(sample.stack)));
				readable = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(sp),
				                             sample.stack, length, &read) && read >= sizeof(DWORD);
				sample.bytesRead = static_cast<DWORD>(read);
			}
		}
	}
	ResumeThread(g_gameThread);

	const int64_t elapsed = ProfQpcNow() - start;
	++g_suspends;
	g_totalCaptureTicks += elapsed;
	g_maxCaptureTicks = (std::max)(g_maxCaptureTicks, elapsed);
	if (elapsed * 1000 > g_frequency) ++g_slowCaptures;
	sample.frameId = frameId;
	sample.ageTicks = start - frameQpc;
	return readable;
}

DWORD WINAPI SampleGameThread(void *)
{
	const ULONGLONG start = GetTickCount64();
	uint64_t lastFrame = 0;
	int64_t lastSample = 0;
	unsigned samplesInFrame = 0;
	StackSample candidate = {};
	const HANDLE waits[] = { g_stop, g_timer };
	for (;;) {
		LARGE_INTEGER due = {};
		due.QuadPart = -static_cast<int64_t>(kSampleIntervalMs) * 10000;
		if (g_timer && SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE)) {
			if (WaitForMultipleObjects(_countof(waits), waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
		} else if (WaitForSingleObject(g_stop, kSampleIntervalMs) != WAIT_TIMEOUT) {
			break;
		}
		if (GetTickCount64() - start >= g_durationMs || g_slowCaptures >= 3) break;
		const int64_t frameQpc = InterlockedCompareExchange64(&g_gameFrameQpc, 0, 0);
		if (!frameQpc) continue;
		const int64_t now = ProfQpcNow();
		if (now - frameQpc < g_frequency * kGameThresholdMs / 1000) continue;
		const uint64_t frameId = static_cast<uint64_t>(InterlockedCompareExchange64(&g_gameFrame, 0, 0));
		if (frameId != lastFrame) {
			lastFrame = frameId;
			samplesInFrame = 0;
		}
		if (samplesInFrame >= 5 && now - lastSample < g_frequency * 8 / 1000) continue;
		if (samplesInFrame >= 16) continue;
		++samplesInFrame;
		lastSample = now;
		if (!Capture(candidate, frameId, frameQpc)) continue;
		const unsigned index = g_sampleCount % kMaxSamples;
		if (g_sampleCount >= kMaxSamples) ++g_overwritten;
		g_stacks[index] = candidate;
		++g_sampleCount;
	}
	return 0;
}

bool IsExecutable(DWORD address)
{
	MEMORY_BASIC_INFORMATION memory = {};
	if (!address || !VirtualQuery(reinterpret_cast<void *>(address), &memory, sizeof(memory)) ||
	    memory.State != MEM_COMMIT || (memory.Protect & PAGE_GUARD)) return false;
	const DWORD protection = memory.Protect & 0xff;
	return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
	       protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

struct Trace {
	std::array<DWORD, kMaxFrames> pcs = {};
	size_t count = 0;
};

struct StackReport {
	std::unique_ptr<StackSample[]> stacks;
	unsigned count = 0;
	ULONG_PTR stackLow = 0;
	ULONG_PTR stackHigh = 0;
	std::array<uint64_t, 15> frameIds = {};
	size_t frameCount = 0;
};

class LocalSymbols {
public:
	explicit LocalSymbols(const StackReport &report) : m_report(report)
	{
		m_library = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!m_library) return;
		m_init = Load<decltype(m_init)>("SymInitializeW");
		m_cleanup = Load<decltype(m_cleanup)>("SymCleanup");
		m_load = Load<decltype(m_load)>("SymLoadModuleExW");
		m_find = Load<decltype(m_find)>("SymFromAddr");
		m_walk = Load<decltype(m_walk)>("StackWalk64");
		m_table = Load<decltype(m_table)>("SymFunctionTableAccess64");
		m_register = Load<decltype(m_register)>("SymRegisterCallback64");
		if (!m_init || !m_cleanup || !m_load || !m_find || !m_walk || !m_table) return;

		HMODULE own = nullptr;
		wchar_t dir[MAX_PATH] = {};
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                      reinterpret_cast<LPCWSTR>(&ProfStackStart), &own) &&
		    GetModuleFileNameW(own, dir, _countof(dir))) {
			if (wchar_t *slash = wcsrchr(dir, L'\\')) *slash = 0;
			m_ready = m_init(this, dir, FALSE) != FALSE;
			if (m_ready && m_register) m_register(this, OnSymbolRead, 0);
		}
	}

	~LocalSymbols()
	{
		if (m_ready) m_cleanup(this);
		if (m_library) FreeLibrary(m_library);
	}

	Trace Unwind(const StackSample &sample)
	{
		Trace trace;
		trace.pcs[trace.count++] = sample.registers.Eip;
		if (m_ready) {
			CONTEXT registers = sample.registers;
			STACKFRAME64 frame = {};
			frame.AddrPC = {registers.Eip, 0, AddrModeFlat};
			frame.AddrFrame = {registers.Ebp, 0, AddrModeFlat};
			frame.AddrStack = {registers.Esp, 0, AddrModeFlat};
			m_snapshot = &sample;
			DWORD64 sp = registers.Esp;
			for (unsigned i = 0; i < kMaxFrames && trace.count < trace.pcs.size(); ++i) {
				if (!m_walk(IMAGE_FILE_MACHINE_I386, this, nullptr, &frame, &registers,
				            ReadMemory, FunctionTable, FindModuleBase, nullptr) ||
				    frame.AddrStack.Offset < sp || frame.AddrStack.Offset - sample.registers.Esp > sample.bytesRead ||
				    frame.AddrPC.Offset > UINT32_MAX || !IsExecutable(static_cast<DWORD>(frame.AddrPC.Offset))) break;
				sp = frame.AddrStack.Offset;
				const DWORD pc = static_cast<DWORD>(frame.AddrPC.Offset);
				if (pc != trace.pcs[trace.count - 1]) trace.pcs[trace.count++] = pc;
			}
			m_snapshot = nullptr;
		}
		if (trace.count == 1 && sample.bytesRead >= 2 * sizeof(DWORD)) {
			DWORD bp = sample.registers.Ebp;
			const DWORD sp = sample.registers.Esp;
			while (trace.count < trace.pcs.size() && bp >= sp && (bp - sp) % sizeof(DWORD) == 0 &&
			       bp - sp <= sample.bytesRead - 2 * sizeof(DWORD)) {
				const unsigned index = (bp - sp) / sizeof(DWORD);
				const DWORD next = sample.stack[index];
				const DWORD pc = sample.stack[index + 1];
				if (!IsExecutable(pc)) break;
				trace.pcs[trace.count++] = pc;
				if (next <= bp) break;
				bp = next;
			}
		}
		return trace;
	}

	std::string Describe(DWORD pc)
	{
		const DWORD base = ModuleBase(pc);
		if (!base) {
			char address[20];
			snprintf(address, sizeof(address), "0x%08lX", pc);
			return address;
		}
		char offset[25];
		snprintf(offset, sizeof(offset), "+0x%lX", pc - base);
		std::string result = m_modules.at(base) + offset;
		if (m_ready) {
			SYMBOL_INFO_PACKAGE symbol = {};
			symbol.si.SizeOfStruct = sizeof(SYMBOL_INFO);
			symbol.si.MaxNameLen = MAX_SYM_NAME;
			DWORD64 displacement = 0;
			if (m_find(this, pc, &displacement, &symbol.si)) {
				char name[124];
				snprintf(name, sizeof(name), " (%.88s+0x%llX)", symbol.si.Name, displacement);
				result += name;
			}
		}
		return result;
	}

private:
	template <typename T>
	T Load(const char *name)
	{
		const FARPROC proc = GetProcAddress(m_library, name);
		T function = nullptr;
		static_assert(sizeof(function) == sizeof(proc));
		memcpy(&function, &proc, sizeof(function));
		return function;
	}

	DWORD ModuleBase(DWORD pc)
	{
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       reinterpret_cast<LPCWSTR>(pc), &module)) return 0;
		const DWORD base = reinterpret_cast<DWORD>(module);
		if (m_modules.find(base) == m_modules.end()) {
			wchar_t path[MAX_PATH] = {};
			GetModuleFileNameW(module, path, _countof(path));
			const wchar_t *name = wcsrchr(path, L'\\');
			char utf8[MAX_PATH] = {};
			WideCharToMultiByte(CP_UTF8, 0, name ? name + 1 : path, -1, utf8, sizeof(utf8), nullptr, nullptr);
			m_modules.emplace(base, utf8);
			if (m_ready) m_load(this, nullptr, path, nullptr, base, 0, nullptr, 0);
		}
		return base;
	}

	static BOOL CALLBACK ReadMemory(HANDLE session, DWORD64 address, PVOID dest, DWORD size, LPDWORD copied)
	{
		*copied = 0;
		const auto &symbols = *static_cast<LocalSymbols *>(session);
		const StackSample *snapshot = symbols.m_snapshot;
		if (address >= symbols.m_report.stackLow && address < symbols.m_report.stackHigh) {
			if (!snapshot) return FALSE;
			const DWORD64 sp = snapshot->registers.Esp;
			if (address < sp || address - sp + size > snapshot->bytesRead) return FALSE;
			memcpy(dest, reinterpret_cast<const uint8_t *>(snapshot->stack) + (address - sp), size);
			*copied = size;
			return TRUE;
		}
		if (address > UINT32_MAX || size > kStackBytes) return FALSE;
		SIZE_T read = 0;
		const BOOL ok = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(static_cast<DWORD>(address)),
		                                  dest, size, &read);
		*copied = static_cast<DWORD>(read);
		return ok;
	}

	static BOOL CALLBACK OnSymbolRead(HANDLE session, ULONG action, ULONG64 data, ULONG64)
	{
		if (action != CBA_READ_MEMORY || !data) return FALSE;
		auto &read = *reinterpret_cast<IMAGEHLP_CBA_READ_MEMORY *>(static_cast<uintptr_t>(data));
		return ReadMemory(session, read.addr, read.buf, read.bytes, read.bytesread);
	}

	static DWORD64 CALLBACK FindModuleBase(HANDLE session, DWORD64 pc)
	{
		if (pc > UINT32_MAX) return 0;
		return static_cast<LocalSymbols *>(session)->ModuleBase(static_cast<DWORD>(pc));
	}

	static PVOID CALLBACK FunctionTable(HANDLE session, DWORD64 pc)
	{
		auto &symbols = *static_cast<LocalSymbols *>(session);
		return FindModuleBase(session, pc) ? symbols.m_table(session, pc) : nullptr;
	}

	const StackReport &m_report;
	HMODULE m_library = nullptr;
	bool m_ready = false;
	const StackSample *m_snapshot = nullptr;
	std::unordered_map<DWORD, std::string> m_modules;
	decltype(&::SymInitializeW) m_init = nullptr;
	decltype(&::SymCleanup) m_cleanup = nullptr;
	decltype(&::SymLoadModuleExW) m_load = nullptr;
	decltype(&::SymFromAddr) m_find = nullptr;
	decltype(&::StackWalk64) m_walk = nullptr;
	decltype(&::SymFunctionTableAccess64) m_table = nullptr;
	decltype(&::SymRegisterCallback64) m_register = nullptr;
};

std::string ReturnCandidates(const StackSample &sample, LocalSymbols &symbols)
{
	std::string list;
	unsigned found = 0;
	const size_t words = (std::min<size_t>)(sample.bytesRead / sizeof(DWORD), 128);
	for (size_t i = 0; i < words && found < 5; ++i) {
		const DWORD pc = sample.stack[i];
		if (pc < 6 || !IsExecutable(pc)) continue;
		uint8_t call[6] = {};
		SIZE_T bytes = 0;
		if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(pc - sizeof(call)), call, sizeof(call), &bytes)) continue;
		if (call[1] != 0xe8 && !(call[0] == 0xff && call[1] == 0x15) &&
		    !(call[4] == 0xff && (call[5] & 0xf8) == 0xd0)) continue;
		const auto name = symbols.Describe(pc);
		if (list.find(name) != std::string::npos) continue;
		if (!list.empty()) list += " | ";
		list += name;
		++found;
	}
	return list;
}

void PrintTrace(LocalSymbols &symbols, const StackSample &sample, size_t spike)
{
	char label[32];
	if (spike) snprintf(label, sizeof(label), "#%02u", static_cast<unsigned>(spike));
	else snprintf(label, sizeof(label), "game hotspot");
	const Trace trace = symbols.Unwind(sample);
	std::string stack;
	for (size_t i = 0; i < trace.count; ++i) {
		if (i) stack += " <- ";
		stack += symbols.Describe(trace.pcs[i]);
	}
	Log("Prof STACK %s frame=%llu age=%.2fms: %s", label, sample.frameId,
	    ProfTicksToMs(sample.ageTicks), stack.c_str());
	if (trace.count < 3) {
		const auto candidates = ReturnCandidates(sample, symbols);
		if (!candidates.empty())
			Log("Prof STACK %s possible return addresses: %s", label, candidates.c_str());
	}
}

SRWLOCK g_symbolLock = SRWLOCK_INIT;

DWORD WINAPI PrintStacks(void *argument)
{
	std::unique_ptr<StackReport> report(static_cast<StackReport *>(argument));
	AcquireSRWLockExclusive(&g_symbolLock);
	{
		LocalSymbols symbols(*report);
		for (size_t frame = 0; frame < report->frameCount; ++frame) {
			const StackSample *first = nullptr;
			const StackSample *last = nullptr;
			unsigned matches = 0;
			for (unsigned i = 0; i < report->count; ++i) {
				const StackSample &sample = report->stacks[i];
				if (sample.frameId != report->frameIds[frame]) continue;
				if (!first || sample.ageTicks < first->ageTicks) first = &sample;
				if (!last || sample.ageTicks > last->ageTicks) last = &sample;
				++matches;
			}
			if (!first) continue;
			Log("Prof STACK #%02u: %u samples on the game thread", static_cast<unsigned>(frame + 1), matches);
			PrintTrace(symbols, *first, frame + 1);
			if (last != first)
				PrintTrace(symbols, *last, frame + 1);
		}
		const StackSample *slowest = std::max_element(report->stacks.get(), report->stacks.get() + report->count,
		    [](const StackSample &a, const StackSample &b) { return a.ageTicks < b.ageTicks; });
		const auto end = report->frameIds.begin() + report->frameCount;
		if (std::find(report->frameIds.begin(), end, slowest->frameId) == end)
			PrintTrace(symbols, *slowest, 0);
	}
	ReleaseSRWLockExclusive(&g_symbolLock);
	return 0;
}

} // namespace

void ProfStackStart(uint32_t durationMs)
{
	ProfStackStop();
	LARGE_INTEGER frequency = {};
	if (!QueryPerformanceFrequency(&frequency) ||
	    !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_gameThread,
	                     THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) {
		Log("Prof STACK: failed to open the game thread");
		return;
	}

	g_durationMs = durationMs;
	g_frequency = frequency.QuadPart;
	g_sampleCount = g_overwritten = g_suspends = g_slowCaptures = 0;
	g_maxCaptureTicks = g_totalCaptureTicks = 0;
	GetCurrentThreadStackLimits(&g_stackLow, &g_stackHigh);
	g_stacks.reset(new (std::nothrow) StackSample[kMaxSamples]{});
	g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
	if (g_stacks && g_stop) g_worker = CreateThread(nullptr, 0, SampleGameThread, nullptr, 0, nullptr);
	if (!g_worker) {
		Log("Prof STACK: failed to start the sampler");
		ProfStackStop();
		return;
	}
	InterlockedExchange(&g_gameThreadId, static_cast<LONG>(GetCurrentThreadId()));
}

void ProfStackFrameBegin(uint64_t frameId, int64_t inputQpc)
{
	if (InterlockedCompareExchange(&g_gameThreadId, 0, 0) != static_cast<LONG>(GetCurrentThreadId())) return;
	InterlockedExchange64(&g_gameFrameQpc, 0);
	InterlockedExchange64(&g_gameFrame, static_cast<LONG64>(frameId));
	InterlockedExchange64(&g_gameFrameQpc, inputQpc);
}

void ProfStackFrameEnd()
{
	if (InterlockedCompareExchange(&g_gameThreadId, 0, 0) == static_cast<LONG>(GetCurrentThreadId()))
		InterlockedExchange64(&g_gameFrameQpc, 0);
}

namespace {

void JoinSampler()
{
	InterlockedExchange(&g_gameThreadId, 0);
	InterlockedExchange64(&g_gameFrameQpc, 0);
	if (!g_worker) return;
	SetEvent(g_stop);
	WaitForSingleObject(g_worker, INFINITE);
	CloseHandle(g_worker);
	g_worker = nullptr;
}

} // namespace

void ProfStackStop()
{
	JoinSampler();
	if (g_stop) CloseHandle(g_stop);
	if (g_gameThread) CloseHandle(g_gameThread);
	if (g_timer) CloseHandle(g_timer);
	g_stop = g_gameThread = g_timer = nullptr;
	g_stacks.reset();
}

void ProfStackReport(const uint64_t *frameIds, size_t frameCount)
{
	if (!g_worker) return;
	JoinSampler();
	const unsigned kept = (std::min)(g_sampleCount, kMaxSamples);
	Log("Prof STACK: %u samples from game regions >=%ums; %u overwritten; %u suspends avg=%.0fus max=%.0fus%s",
	    kept, kGameThresholdMs, g_overwritten, g_suspends,
	    g_suspends ? 1000.0 * ProfTicksToMs(g_totalCaptureTicks) / g_suspends : 0.0,
	    1000.0 * ProfTicksToMs(g_maxCaptureTicks), g_slowCaptures >= 3 ? " (sampling stopped after three slow captures)" : "");
	if (kept) {
		auto *report = new (std::nothrow) StackReport;
		if (report) {
			report->count = kept;
			report->stackLow = g_stackLow;
			report->stackHigh = g_stackHigh;
			report->frameCount = (std::min)(frameCount, report->frameIds.size());
			if (report->frameCount) std::copy_n(frameIds, report->frameCount, report->frameIds.begin());
			report->stacks = std::move(g_stacks);
			if (HANDLE worker = CreateThread(nullptr, 0, PrintStacks, report, 0, nullptr)) {
				CloseHandle(worker);
			} else {
				delete report;
				Log("Prof STACK: failed to start the stack report");
			}
		}
	}
	ProfStackStop();
}
