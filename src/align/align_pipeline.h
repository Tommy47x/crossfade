#pragma once

#include "align_types.h"

namespace align
{

bool run_alignment(const AlignOptions &options, const ProgressCallback &progress,
                   AlignmentResult &out);

// True when the optional multi-voice diarization stage was compiled in.
bool diarization_supported();

} // namespace align
