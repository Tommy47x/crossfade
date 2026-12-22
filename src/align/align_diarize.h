#pragma once

#include <string>
#include <vector>

namespace align
{

// Line-level multi-voice tagging. Only compiled when
// CROSSFADE_ENABLE_VOICE_DIARIZATION is ON; when OFF the pipeline never calls
// this and explicit Enhanced LRC v1:/v2: tags still work.
bool diarization_enabled_in_build();
bool run_line_diarization(const std::vector<float> &lead_16k,
                          const std::vector<int> &line_start_ms,
                          const std::vector<int> &line_end_ms,
                          int num_speakers_hint,
                          std::vector<std::string> &out_voice_ids,
                          std::string &error);

} // namespace align
