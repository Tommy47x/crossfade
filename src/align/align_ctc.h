#pragma once

#include "align_types.h"

#include <string>
#include <vector>

namespace align
{

void log_softmax_inplace(std::vector<float> &values);

int ctc_min_frames(const std::vector<int> &tokens);

// Log-space CTC Viterbi forced alignment. `log_probs` is [frames][vocab].
// Frame timings are given by each frame's center and a common frame duration.
// `star_id` (if >= 0) is accepted as an alternative silence/wildcard symbol in
// blank states so ad-libs and instrumental gaps do not stretch words.
bool ctc_forced_align(const std::vector<std::vector<float>> &log_probs,
                      const std::vector<double> &frame_centers,
                      double frame_dur_sec,
                      const std::vector<int> &tokens,
                      int blank_id,
                      int star_id,
                      std::vector<double> &token_start_sec,
                      std::vector<double> &token_end_sec,
                      std::string &error);

} // namespace align
