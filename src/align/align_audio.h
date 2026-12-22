#pragma once

#include "align_onnx.h"
#include "align_types.h"

#include <functional>
#include <string>
#include <vector>

namespace align
{

bool probe_audio_duration(const std::string &audio_path, double &duration_sec,
                          std::string &error);

// Decode mono 16 kHz float32 PCM directly (used when vocal separation is off).
bool decode_mono_16k(const std::string &audio_path, std::vector<float> &samples,
                     std::string &error);

// Optional Stage 1: decode stereo 44.1 kHz, run the chunked MDX-Net STFT
// model, optionally subtract an instrumental stem, overlap-add and resample
// the isolated vocals to mono 16 kHz.
bool separate_vocals_to_16k_mono(const std::string &audio_path,
                                 const std::string &vocal_model_path,
                                 const MdxMeta &meta,
                                 const std::string &ep, int threads,
                                 const std::string &tmp_dir,
                                 std::vector<float> &samples_16k,
                                 const std::function<void(int)> &progress,
                                 std::string &error, int device_id = 0,
                                 const std::string &profile_prefix = "stage1");

// Stage 1b: run the same MDX runner on an already-isolated 16 kHz mono vocal
// stem to produce a lead-only 16 kHz mono stem (caller subtracts for backing).
bool separate_stem_to_16k_mono(const std::vector<float> &stem_16k,
                               const std::string &stem_model_path,
                               const MdxMeta &meta,
                               const std::string &ep, int threads,
                               const std::string &tmp_dir,
                               std::vector<float> &lead_16k,
                               const std::function<void(int)> &progress,
                               std::string &error, int device_id = 0,
                               const std::string &profile_prefix = "stage1b");

void compute_rms_envelope(const std::vector<float> &samples, int hop_samples,
                          std::vector<float> &rms);

} // namespace align
