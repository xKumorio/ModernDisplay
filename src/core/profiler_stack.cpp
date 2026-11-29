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
#include <vector>

namespace {

constexpr unsigned kStackBytes = 4096;
constexpr unsigned kMaxSamples = 8192;
constexpr DWORD kSampleIntervalMs = 2;
constexpr uint32_t kGameThresholdMs = 0;
constexpr unsigned kMaxFrames = 12;

struct StackSample {
	CONTEXT registers;
	uint64_t frameId;
	int64_t ageTicks;
	int32_t phase;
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
volatile LONG g_curPhase = kProfPhaseWorld3D;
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
	sample.phase = InterlockedCompareExchange(&g_curPhase, 0, 0);
	if (previous == 0 && InterlockedCompareExchange64(&g_gameFrameQpc, 0, 0) == frameQpc &&
	    static_cast<uint64_t>(InterlockedCompareExchange64(&g_gameFrame, 0, 0)) == frameId) {
		sample.phase = InterlockedCompareExchange(&g_curPhase, 0, 0);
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
		if (samplesInFrame >= 64) continue;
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

	std::string ModuleName(DWORD pc)
	{
		const DWORD page = pc >> 12;
		auto it = m_pageModBase.find(page);
		DWORD base = 0;
		if (it != m_pageModBase.end()) {
			base = it->second;
		} else {
			base = ModuleBase(pc);
			m_pageModBase.emplace(page, base);
		}
		return base ? m_modules.at(base) : std::string("<dynamic>");
	}

	const std::string &BucketKey(DWORD pc)
	{
		const DWORD cacheKey = pc & ~0x3Ful;
		auto it = m_bucketCache.find(cacheKey);
		if (it != m_bucketCache.end()) return it->second;
		const DWORD page = pc >> 12;
		auto pit = m_pageModBase.find(page);
		DWORD base = 0;
		if (pit != m_pageModBase.end()) {
			base = pit->second;
		} else {
			base = ModuleBase(pc);
			m_pageModBase.emplace(page, base);
		}
		if (!base) {
			static const std::string kDyn = "<dynamic>";
			return kDyn;
		}
		if (m_ready) {
			SYMBOL_INFO_PACKAGE symbol = {};
			symbol.si.SizeOfStruct = sizeof(SYMBOL_INFO);
			symbol.si.MaxNameLen = MAX_SYM_NAME;
			DWORD64 displacement = 0;
			// Only attach symbol name when displacement is tight (<1 KB), so export-only DLLs
			// without PDBs don't lump 64 KB of unrelated functions under one distant export.
			if (m_find(this, pc, &displacement, &symbol.si) && displacement < 0x400u) {
				char buf[160];
				snprintf(buf, sizeof(buf), "%s!%.96s", m_modules.at(base).c_str(), symbol.si.Name);
				return m_bucketCache.emplace(cacheKey, buf).first->second;
			}
		}
		char buf[96];
		snprintf(buf, sizeof(buf), "%s+0x%lX", m_modules.at(base).c_str(), (pc - base) & ~0x3Ful);
		return m_bucketCache.emplace(cacheKey, buf).first->second;
	}

	bool IsExecPageCached(DWORD pc)
	{
		if (pc < 0x00400000u || pc >= 0x7FFF0000u) return false;
		const DWORD page = pc >> 12;
		auto it = m_execPageCache.find(page);
		if (it != m_execPageCache.end()) return it->second;
		const bool ok = IsExecutable(pc);
		m_execPageCache.emplace(page, ok);
		return ok;
	}

	bool IsCallReturnSite(DWORD pc)
	{
		if (pc < 0x00400007u || pc >= 0x7FFF0000u) return false;
		auto it = m_callSiteCache.find(pc);
		if (it != m_callSiteCache.end()) return it->second;
		bool ok = false;
		if (IsExecPageCached(pc)) {
			uint8_t b[7] = {};
			SIZE_T got = 0;
			if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(pc - 7u), b, sizeof(b), &got) && got == sizeof(b)) {
				// b[6]=pc-1, b[5]=pc-2, b[4]=pc-3, b[3]=pc-4, b[2]=pc-5, b[1]=pc-6, b[0]=pc-7
				if (b[2] == 0xE8) ok = true;                                              // call rel32 (5 bytes)
				else if (b[1] == 0xFF && (b[2] == 0x15 || (b[2] >= 0x90 && b[2] <= 0x97))) ok = true; // call [imm32] / call [reg+disp32] (6 bytes)
				else if (b[5] == 0xFF && ((b[6] >= 0xD0 && b[6] <= 0xD7) || (b[6] >= 0x10 && b[6] <= 0x17 && b[6] != 0x14 && b[6] != 0x15))) ok = true; // call reg / [reg] (2 bytes)
				else if (b[4] == 0xFF && (b[5] >= 0x50 && b[5] <= 0x57 && b[5] != 0x54)) ok = true; // call [reg+disp8] (3 bytes)
				else if (b[3] == 0xFF && b[4] == 0x54) ok = true;                         // call [sib+disp8] (4 bytes)
				else if (b[0] == 0xFF && b[1] == 0x94) ok = true;                         // call [sib+disp32] (7 bytes)
			}
		}
		m_callSiteCache.emplace(pc, ok);
		return ok;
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
	std::unordered_map<DWORD, DWORD>       m_pageModBase;
	std::unordered_map<DWORD, std::string> m_bucketCache;
	std::unordered_map<DWORD, bool>        m_execPageCache;
	std::unordered_map<DWORD, bool>        m_callSiteCache;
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
		for (size_t frame = 0; frame < report->frameCount && frame < 5; ++frame) {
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

		// Aggregate unbiased full-frame CPU hotspot breakdown (leaf + FPO-safe inclusive + per-phase)
		if (report->count >= 4) {
			struct LeafStat {
				unsigned total = 0;
				unsigned byPhase[kProfPhaseCount] = {};
			};
			unsigned phaseTotals[kProfPhaseCount] = {};
			std::unordered_map<std::string, unsigned> modCounts;
			std::unordered_map<std::string, LeafStat> leafCounts;
			std::unordered_map<std::string, unsigned> inclCounts;
			std::unordered_map<std::string, unsigned> phaseIncl[kProfPhaseCount];
			std::vector<const std::string *> seen;
			seen.reserve(48);

			for (unsigned i = 0; i < report->count; ++i) {
				const StackSample &s = report->stacks[i];
				const int ph = (s.phase >= 0 && s.phase < kProfPhaseCount) ? s.phase : kProfPhaseWorld3D;
				++phaseTotals[ph];
				++modCounts[symbols.ModuleName(s.registers.Eip)];

				const std::string &leafKey = symbols.BucketKey(s.registers.Eip);
				auto &ls = leafCounts[leafKey];
				++ls.total;
				++ls.byPhase[ph];

				seen.clear();
				auto addIncl = [&](const std::string &k) {
					for (const std::string *p : seen) {
						if (*p == k) return;
					}
					seen.push_back(&k);
					++inclCounts[k];
					++phaseIncl[ph][k];
				};
				addIncl(leafKey);

				// Fast EBP chain walk (0 syscalls) + FPO-proof verified CALL return-address scan
				if (s.bytesRead >= 2 * sizeof(DWORD)) {
					DWORD bp = s.registers.Ebp;
					const DWORD sp = s.registers.Esp;
					for (int depth = 0; depth < 16 && bp >= sp && (bp - sp) % sizeof(DWORD) == 0 &&
					     bp - sp <= s.bytesRead - 2 * sizeof(DWORD); ++depth) {
						const unsigned idx = (bp - sp) / sizeof(DWORD);
						const DWORD next = s.stack[idx];
						const DWORD pc = s.stack[idx + 1];
						if (!symbols.IsExecPageCached(pc)) break;
						addIncl(symbols.BucketKey(pc));
						if (next <= bp) break;
						bp = next;
					}
				}
				const size_t words = (std::min<size_t>)(s.bytesRead / sizeof(DWORD), 256);
				for (size_t w = 0; w < words && seen.size() < 40; ++w) {
					const DWORD pc = s.stack[w];
					if (symbols.IsCallReturnSite(pc))
						addIncl(symbols.BucketKey(pc));
				}
			}

			auto sortU = [](const std::unordered_map<std::string, unsigned> &m) {
				std::vector<std::pair<std::string, unsigned>> v(m.begin(), m.end());
				std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
				return v;
			};
			const double inv = 100.0 / (double)report->count;
			Log("Prof STACK PHASES (%u samples): preIn=%.1f%% (%u) | world3d=%.1f%% (%u) | ui2d=%.1f%% (%u) | pres=%.1f%% (%u)",
			    report->count,
			    phaseTotals[kProfPhasePreInput] * inv, phaseTotals[kProfPhasePreInput],
			    phaseTotals[kProfPhaseWorld3D]  * inv, phaseTotals[kProfPhaseWorld3D],
			    phaseTotals[kProfPhaseUi2D]     * inv, phaseTotals[kProfPhaseUi2D],
			    phaseTotals[kProfPhasePresent]  * inv, phaseTotals[kProfPhasePresent]);

			auto mods = sortU(modCounts);
			std::string modLine;
			for (size_t i = 0; i < mods.size() && i < 12; ++i) {
				char buf[96];
				snprintf(buf, sizeof(buf), "%s%s %.1f%%", i ? " | " : "", mods[i].first.c_str(), mods[i].second * inv);
				modLine += buf;
			}
			Log("Prof STACK MODULES: %s", modLine.c_str());

			std::vector<std::pair<std::string, LeafStat>> leaves(leafCounts.begin(), leafCounts.end());
			std::sort(leaves.begin(), leaves.end(), [](const auto &a, const auto &b) { return a.second.total > b.second.total; });
			for (size_t i = 0; i < leaves.size() && i < 20; ++i) {
				const auto &st = leaves[i].second;
				Log("Prof STACK LEAF #%02u: %5.1f%% (%u | pre:%u 3d:%u 2d:%u) %s",
				    static_cast<unsigned>(i + 1), st.total * inv, st.total,
				    st.byPhase[kProfPhasePreInput], st.byPhase[kProfPhaseWorld3D], st.byPhase[kProfPhaseUi2D],
				    leaves[i].first.c_str());
			}

			auto incls = sortU(inclCounts);
			for (size_t i = 0; i < incls.size() && i < 25; ++i) {
				Log("Prof STACK INCL #%02u: %5.1f%% (%u) %s",
				    static_cast<unsigned>(i + 1), incls[i].second * inv, incls[i].second, incls[i].first.c_str());
			}

			static const char *const kPhaseNames[3] = { "PRE_INPUT", "WORLD_3D", "UI_2D" };
			static const size_t kPhaseLimits[3] = { 6, 8, 8 };
			for (int ph = 0; ph < 3; ++ph) {
				if (phaseTotals[ph] < 4) continue;
				const double pInv = 100.0 / (double)phaseTotals[ph];
				auto topP = sortU(phaseIncl[ph]);
				for (size_t i = 0; i < topP.size() && i < kPhaseLimits[ph]; ++i) {
					Log("Prof STACK [%s] #%02u: %5.1f%% of phase (%5.1f%% total) %s",
					    kPhaseNames[ph], static_cast<unsigned>(i + 1),
					    topP[i].second * pInv, topP[i].second * inv, topP[i].first.c_str());
				}
			}
		}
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

void ProfStackFrameBegin(uint64_t frameId, int64_t inputQpc, ProfPhase phase)
{
	if (InterlockedCompareExchange(&g_gameThreadId, 0, 0) != static_cast<LONG>(GetCurrentThreadId())) return;
	InterlockedExchange(&g_curPhase, static_cast<LONG>(phase));
	InterlockedExchange64(&g_gameFrameQpc, 0);
	InterlockedExchange64(&g_gameFrame, static_cast<LONG64>(frameId));
	InterlockedExchange64(&g_gameFrameQpc, inputQpc);
}

void ProfStackSetPhase(ProfPhase phase)
{
	if (InterlockedCompareExchange(&g_gameThreadId, 0, 0) == static_cast<LONG>(GetCurrentThreadId()))
		InterlockedExchange(&g_curPhase, static_cast<LONG>(phase));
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
				WaitForSingleObject(worker, 3000);
				CloseHandle(worker);
			} else {
				delete report;
				Log("Prof STACK: failed to start the stack report");
			}
		}
	}
	ProfStackStop();
}
