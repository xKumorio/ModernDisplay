#pragma once

#include <stddef.h>
#include <stdint.h>

enum ProfPhase : int32_t {
	kProfPhasePreInput = 0,
	kProfPhaseWorld3D  = 1,
	kProfPhaseUi2D     = 2,
	kProfPhasePresent  = 3,
	kProfPhaseCount    = 4,
};

void ProfStackStart(uint32_t durationMs);
void ProfStackFrameBegin(uint64_t frameId, int64_t inputQpc, ProfPhase phase = kProfPhaseWorld3D);
void ProfStackSetPhase(ProfPhase phase);
void ProfStackFrameEnd();
void ProfStackStop();
void ProfStackReport(const uint64_t *frameIds, size_t frameCount);
