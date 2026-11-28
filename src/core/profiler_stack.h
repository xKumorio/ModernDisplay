#pragma once

#include <stddef.h>
#include <stdint.h>

void ProfStackStart(uint32_t durationMs);
void ProfStackFrameBegin(uint64_t frameId, int64_t inputQpc);
void ProfStackFrameEnd();
void ProfStackStop();
void ProfStackReport(const uint64_t *frameIds, size_t frameCount);
