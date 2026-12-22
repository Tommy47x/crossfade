#pragma once

#include "align_types.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace align
{

struct MdxMeta
{
    int n_fft = 6144;
    int hop_length = 1024;
    int dim_f = 2048;
    int dim_t = 256;
    float compensate = 1.0f;
    bool output_is_instrumental = false;
};

bool load_mdx_meta(const std::string &model_path, MdxMeta &out, std::string &error);

class MdxVocalModel
{
public:
    MdxVocalModel();
    ~MdxVocalModel();
    MdxVocalModel(const MdxVocalModel &) = delete;
    MdxVocalModel &operator=(const MdxVocalModel &) = delete;

    bool load(const std::string &model_path, const MdxMeta &meta,
              const std::string &ep, int threads, std::string &error,
              int device_id = 0);
    // Input/output are channel-major [4, dim_f, dim_t]: real/imag L/R.
    bool run(const std::vector<float> &input, std::vector<float> &output,
             std::string &error);
    void unload();
    // Profiling bucket prefix ("stage1" or "stage1b").
    void set_profile_prefix(const std::string &prefix);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string profile_prefix_ = "stage1";
};

class CtcOnnxModel
{
public:
    CtcOnnxModel();
    ~CtcOnnxModel();
    CtcOnnxModel(const CtcOnnxModel &) = delete;
    CtcOnnxModel &operator=(const CtcOnnxModel &) = delete;

    bool load(const std::string &model_path, const std::string &ep, int threads,
              std::string &error, int device_id = 0,
              int64_t fixed_sequence_samples = 0);
    int64_t fixed_sequence_samples() const;
    bool infer(const std::vector<float> &samples_16k, std::vector<float> &logits,
               int &frames, int &vocab_size, std::string &error);
    void unload();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

bool onnx_sync_compiled();
std::string onnx_runtime_status();
bool dml_compiled();
std::string onnx_last_provider();
void set_require_gpu(bool strict);
bool require_gpu();
int default_align_threads();

} // namespace align
