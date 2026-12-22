#include "align_onnx.h"
#include "align_profile.h"
#include "json_value.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <chrono>
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
#include <onnxruntime_cxx_api.h>
#endif
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dml_provider_factory.h>
#include <dxgi.h>
#include <windows.h>
#endif

namespace align
{
namespace
{
bool file_exists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

std::string read_text_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

std::mutex g_provider_mutex;
std::string g_last_provider = "CPU";
std::atomic<bool> g_require_gpu{false};
void set_last_provider(const std::string &p)
{
    std::lock_guard<std::mutex> lock(g_provider_mutex);
    g_last_provider = p;
}
void set_require_gpu(bool strict)
{
    g_require_gpu.store(strict, std::memory_order_release);
}
bool require_gpu()
{
    return g_require_gpu.load(std::memory_order_acquire);
}
std::string get_last_provider()
{
    std::lock_guard<std::mutex> lock(g_provider_mutex);
    return g_last_provider;
}
void log_line(const std::string &msg)
{
    std::fprintf(stderr, "[crossfade-align] %s\n", msg.c_str());
    std::fflush(stderr);
}

bool onnx_sync_compiled()
{
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
    return true;
#else
    return false;
#endif
}

bool dml_compiled()
{
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
    return true;
#else
    return false;
#endif
}

std::string onnx_last_provider()
{
    return get_last_provider();
}

std::string onnx_runtime_status()
{
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
    return std::string("ONNX Runtime enabled") +
           (dml_compiled() ? " (DirectML support compiled; CPU/XNNPACK fallback)"
                           : " (CPU/XNNPACK)");
#else
    return "ONNX Runtime support is not enabled in this build";
#endif
}

int default_align_threads()
{
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw <= 1)
        return 1;
    return std::max(1, (int)(hw / 2));
}

bool load_mdx_meta(const std::string &model_path, MdxMeta &out, std::string &error)
{
    out = MdxMeta{};
    if (model_path.empty())
    {
        error = "Missing vocal separation model path";
        return false;
    }
    std::filesystem::path mp(model_path);
    std::vector<std::string> candidates;
    candidates.push_back(model_path + ".json");
    candidates.push_back(mp.replace_extension(".json").string());
    candidates.push_back(model_path + ".meta.json");
    std::string meta_path;
    for (const std::string &c : candidates)
        if (file_exists(c))
        {
            meta_path = c;
            break;
        }
    if (meta_path.empty())
    {
        error = "Missing vocal model metadata JSON next to the ONNX model";
        return false;
    }
    const std::string json = read_text_file(meta_path);
    jsonv::Value root;
    std::string parse_err;
    if (!jsonv::Value::parse(json, root, parse_err) || !root.is_object())
    {
        error = "Invalid vocal model metadata JSON";
        return false;
    }
    auto pick_int = [&](std::initializer_list<const char *> keys, int fallback) {
        for (const char *k : keys)
        {
            const jsonv::Value &v = root.get(k);
            if (v.is_number())
                return (int)v.as_int(fallback);
        }
        return fallback;
    };
    auto pick_double = [&](std::initializer_list<const char *> keys, double fallback) {
        for (const char *k : keys)
        {
            const jsonv::Value &v = root.get(k);
            if (v.is_number())
                return v.as_double(fallback);
        }
        return fallback;
    };
    out.n_fft = pick_int({"n_fft", "nfft", "fft_size"}, 6144);
    out.hop_length = pick_int({"hop_length", "hop", "hop_size"}, 1024);
    out.dim_f = pick_int({"dim_f", "dimF", "freq_bins"}, 2048);
    out.dim_t = pick_int({"dim_t", "dimT", "time_frames"}, 256);
    out.compensate = (float)pick_double({"compensate", "normalize"}, 1.0f);
    if (out.n_fft < 64 || out.hop_length < 16 || out.hop_length > out.n_fft ||
        out.dim_f < 1 || out.dim_t < 2)
    {
        error = "Vocal model metadata has invalid STFT dimensions";
        return false;
    }
    if (const jsonv::Value &outv = root.get("output"); outv.is_string())
    {
        const std::string s = outv.as_string();
        out.output_is_instrumental = s == "instrumental" || s == "instrument" ||
                                     s == "instrumental_stem" || s == "other";
    }
    auto is_bool_value = [](const jsonv::Value &v) {
        return v.type() == jsonv::Value::Type::Bool;
    };
    if (is_bool_value(root.get("outputs_instrumental")))
        out.output_is_instrumental = root.get("outputs_instrumental").as_bool(false);
    else if (is_bool_value(root.get("instrumental")))
        out.output_is_instrumental = root.get("instrumental").as_bool(false);
    else if (is_bool_value(root.get("output_is_instrumental")))
        out.output_is_instrumental = root.get("output_is_instrumental").as_bool(false);
    return true;
}

// ---------------------------------------------------------------------------
// ONNX Runtime implementation (optional build)
// ---------------------------------------------------------------------------
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
namespace
{
bool ort_verbose()
{
    const char *v = std::getenv("CROSSFADE_ORT_VERBOSE");
    return v && *v && std::strcmp(v, "0") != 0;
}

struct OrtSessionState
{
    static OrtLoggingLevel env_log_level()
    {
        return ort_verbose() ? ORT_LOGGING_LEVEL_VERBOSE : ORT_LOGGING_LEVEL_WARNING;
    }
    Ort::Env env{env_log_level(), "crossfade-align"};
    std::unique_ptr<Ort::Session> session;
    std::vector<std::string> input_names_storage;
    std::vector<std::string> output_names_storage;
    std::vector<const char *> input_names;
    std::vector<const char *> output_names;
    std::vector<std::vector<int64_t>> input_shapes;
    std::vector<ONNXTensorElementDataType> input_types;
    bool used_dml = false;
    int64_t fixed_sequence_length = 0;
};

void try_append_ep(Ort::SessionOptions &opts, const std::string &ep, bool &used,
                   std::string &last_error)
{
#if defined(ORT_API_VERSION) && ORT_API_VERSION >= 17
    try
    {
        std::unordered_map<std::string, std::string> options;
        opts.AppendExecutionProvider(ep, options);
        used = true;
    }
    catch (const std::exception &e)
    {
        last_error = e.what();
    }
#else
    (void)opts;
    (void)ep;
    (void)used;
    last_error = "ONNX Runtime is too old for dynamic execution provider selection";
#endif
}

#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
std::string dml_adapter_name(int device_id)
{
    IDXGIFactory *factory = nullptr;
    if (FAILED(CreateDXGIFactory(__uuidof(IDXGIFactory), (void **)&factory)) || !factory)
        return "adapter " + std::to_string(device_id);
    std::string result = "adapter " + std::to_string(device_id);
    IDXGIAdapter *adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        if (!adapter)
            break;
        DXGI_ADAPTER_DESC desc{};
        adapter->GetDesc(&desc);
        const int idx = (int)i;
        if (idx == device_id)
        {
            const int n = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                                              nullptr, 0, nullptr, nullptr);
            if (n > 1)
            {
                std::string name((size_t)n - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                                    name.data(), n, nullptr, nullptr);
                result = "adapter " + std::to_string(device_id) + " (" + name + ")";
            }
            adapter->Release();
            break;
        }
        adapter->Release();
    }
    factory->Release();
    return result;
}

bool try_append_dml(Ort::SessionOptions &opts, int device_id, std::string &reason)
{
    // DirectML requires memory pattern disabled and sequential execution mode.
    opts.DisableMemPattern();
    opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    OrtStatus *st = OrtSessionOptionsAppendExecutionProvider_DML(opts, device_id);
    if (st)
    {
        const char *msg = Ort::GetApi().GetErrorMessage(st);
        reason = msg ? msg : "DirectML execution provider unavailable";
        Ort::GetApi().ReleaseStatus(st);
        return false;
    }
    return true;
}
#endif

bool configure_session_options(Ort::SessionOptions &opts, const std::string &ep,
                               int threads, int device_id, bool allow_dml,
                               int64_t fixed_sequence_length, std::string &error,
                               bool &used_dml, bool &used_xnnpack)
{
    used_dml = false;
    used_xnnpack = false;
    const int n_threads = threads > 0 ? threads : default_align_threads();
    opts.SetIntraOpNumThreads(n_threads);
    opts.SetInterOpNumThreads(1);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    if (const char *v = std::getenv("CROSSFADE_ORT_PROFILE"))
    {
        if (*v)
        {
#ifdef _WIN32
            const std::wstring wprof = std::filesystem::u8path(v).wstring();
            opts.EnableProfiling(wprof.c_str());
#else
            opts.EnableProfiling(v);
#endif
        }
    }
    std::string want = ep;
    for (char &c : want)
        c = (char)std::tolower((unsigned char)c);
    if (want.empty())
        want = "auto";

#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
    auto select_dml = [&]() -> bool {
        std::string reason;
        if (try_append_dml(opts, device_id, reason))
        {
            used_dml = true;
            if (fixed_sequence_length > 0)
            {
                try
                {
                    opts.AddFreeDimensionOverrideByName("batch_size", 1);
                    opts.AddFreeDimensionOverrideByName("sequence_length",
                                                        fixed_sequence_length);
                }
                catch (const std::exception &e)
                {
                    log_line(std::string("Fixed-shape override failed: ") + e.what());
                }
            }
            const std::string adapter = dml_adapter_name(device_id);
            log_line("DirectML execution provider selected: " + adapter);
            set_last_provider("DirectML " + adapter);
            return true;
        }
        log_line("DirectML execution provider unavailable (" + reason +
                 "); falling back to CPU/XNNPACK");
        return false;
    };
#else
    (void)device_id;
    (void)allow_dml;
    (void)fixed_sequence_length;
#endif

    const bool strict = require_gpu();
    if (want == "auto")
    {
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
        if (allow_dml && select_dml())
            return true;
        if (strict)
        {
            error = "DirectML execution provider could not be initialized "
                    "(--require-gpu)";
            return false;
        }
#else
#if defined(_WIN32)
        log_line("DirectML not compiled in this build; using CPU execution provider");
#else
        log_line("DirectML not available on this platform/build; using CPU execution provider");
#endif
        if (strict)
        {
            error = "DirectML support is not compiled in this build (--require-gpu)";
            return false;
        }
#endif
        set_last_provider("CPU");
        log_line("CPU execution provider selected");
        return true;
    }
    if (want == "cpu")
    {
        if (strict)
        {
            error = "--require-gpu rejects --ep cpu";
            return false;
        }
        set_last_provider("CPU");
        log_line("CPU execution provider selected");
        return true;
    }
    if (want == "dml")
    {
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
        if (allow_dml && select_dml())
            return true;
        if (strict)
        {
            error = "DirectML execution provider unavailable (--require-gpu)";
            return false;
        }
        log_line("Warning: DirectML was requested but could not be initialized; "
                 "falling back to CPU");
        set_last_provider("CPU");
        return true;
#else
        if (strict)
        {
            error = "DirectML provider is not compiled in this build (--require-gpu)";
            return false;
        }
        log_line("Warning: DirectML was requested but this build has no DirectML "
                 "provider; falling back to CPU");
        set_last_provider("CPU");
        return true;
#endif
    }
    if (want == "xnnpack")
    {
        bool used = false;
        std::string ep_err;
        try_append_ep(opts, "XNNPACK", used, ep_err);
        if (used)
        {
            used_xnnpack = true;
            set_last_provider("XNNPACK");
            log_line("XNNPACK execution provider selected");
            return true;
        }
        log_line("Warning: XNNPACK unavailable" +
                 (ep_err.empty() ? std::string() : " (" + ep_err + ")") +
                 "; falling back to CPU");
        set_last_provider("CPU");
        return true;
    }
    if (want == "cuda")
    {
        bool used = false;
        std::string ep_err;
        try_append_ep(opts, "CUDA", used, ep_err);
        if (!used)
        {
            error = "CUDA execution provider is unavailable" +
                    (ep_err.empty() ? std::string() : ": " + ep_err);
            return false;
        }
        set_last_provider("CUDA");
        log_line("CUDA execution provider selected");
        return true;
    }
    error = "Unknown execution provider: " + ep;
    return false;
}

std::wstring session_path_wide(const std::string &path)
{
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::u8path(path);
    std::wstring w = p.wstring();
    if (!w.empty())
        return w;
    return std::wstring(path.begin(), path.end());
}

bool create_session(const std::string &model_path, const std::string &ep, int threads,
                    int device_id, OrtSessionState &st, std::string &error,
                    int64_t fixed_sequence_length = 0)
{
    if (!file_exists(model_path))
    {
        error = "ONNX model not found: " + model_path;
        return false;
    }
    st.session.reset();
    st.input_names_storage.clear();
    st.output_names_storage.clear();
    st.input_names.clear();
    st.output_names.clear();
    st.input_shapes.clear();
    st.input_types.clear();

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        Ort::SessionOptions opts;
        bool used_dml = false, used_xnnpack = false;
        const bool allow_dml = attempt == 0;
        std::string cfg_error;
        if (!configure_session_options(opts, ep, threads, device_id, allow_dml,
                                       fixed_sequence_length, cfg_error, used_dml,
                                       used_xnnpack))
        {
            error = cfg_error;
            return false;
        }
        try
        {
#ifdef _WIN32
            const std::wstring wpath = session_path_wide(model_path);
            st.session = std::make_unique<Ort::Session>(st.env, wpath.c_str(), opts);
#else
            st.session = std::make_unique<Ort::Session>(st.env, model_path.c_str(), opts);
#endif
            Ort::AllocatorWithDefaultOptions alloc;
            const size_t nin = st.session->GetInputCount();
            const size_t nout = st.session->GetOutputCount();
            if (nin == 0 || nout == 0)
            {
                error = "ONNX model has no inputs or outputs";
                st.session.reset();
                return false;
            }
            st.input_names_storage.clear();
            st.output_names_storage.clear();
            st.input_names.clear();
            st.output_names.clear();
            st.input_shapes.clear();
            st.input_types.clear();
            for (size_t i = 0; i < nin; ++i)
            {
                auto allocated = st.session->GetInputNameAllocated(i, alloc);
                st.input_names_storage.emplace_back(allocated.get());
                auto info = st.session->GetInputTypeInfo(i);
                auto tensor_info = info.GetTensorTypeAndShapeInfo();
                st.input_shapes.push_back(tensor_info.GetShape());
                st.input_types.push_back(tensor_info.GetElementType());
                if (ort_verbose())
                {
                    std::string shape_str;
                    for (int64_t d : st.input_shapes.back())
                        shape_str += (shape_str.empty() ? "" : ",") + std::to_string(d);
                    std::string sym_str;
                    for (const char *s : tensor_info.GetSymbolicDimensions())
                        sym_str += (sym_str.empty() ? "" : ",") + std::string(s ? s : "");
                    std::fprintf(stderr, "[onnx] input %s shape=[%s] symbolic=[%s]\n",
                                 st.input_names_storage.back().c_str(),
                                 shape_str.c_str(), sym_str.c_str());
                }
            }
            for (size_t i = 0; i < nout; ++i)
            {
                auto allocated = st.session->GetOutputNameAllocated(i, alloc);
                st.output_names_storage.emplace_back(allocated.get());
            }
            for (const std::string &s : st.input_names_storage)
                st.input_names.push_back(s.c_str());
            for (const std::string &s : st.output_names_storage)
                st.output_names.push_back(s.c_str());
            st.used_dml = used_dml;
            st.fixed_sequence_length = used_dml ? fixed_sequence_length : 0;
            return true;
        }
        catch (const std::exception &e)
        {
            st.session.reset();
            st.input_names_storage.clear();
            st.output_names_storage.clear();
            st.input_names.clear();
            st.output_names.clear();
            st.input_shapes.clear();
            st.input_types.clear();
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
            if (used_dml && attempt == 0)
            {
                if (require_gpu())
                {
                    error = std::string("DirectML session creation failed: ") + e.what();
                    return false;
                }
                log_line(std::string("DirectML session creation failed (") + e.what() +
                         "); falling back to CPU/XNNPACK");
                error.clear();
                continue;
            }
#endif
            error = std::string("Failed to load ONNX model: ") + e.what();
            return false;
        }
    }
    error = "Failed to load ONNX model";
    return false;
}
} // namespace
struct MdxVocalModel::Impl : OrtSessionState
{
    MdxMeta meta;
    float scale = 1.0f;
};

MdxVocalModel::MdxVocalModel() = default;
MdxVocalModel::~MdxVocalModel() = default;

bool MdxVocalModel::load(const std::string &model_path, const MdxMeta &meta,
                         const std::string &ep, int threads, std::string &error,
                         int device_id)
{
    const auto t0 = std::chrono::steady_clock::now();
    auto impl = std::make_unique<Impl>();
    impl->meta = meta;
    impl->scale = meta.compensate > 0.01f ? meta.compensate : 1.0f;
    if (!create_session(model_path, ep, threads, device_id, *impl, error))
        return false;
    impl_ = std::move(impl);
    profile_add(profile_prefix_ + "_load",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                    .count());
    return true;
}

void MdxVocalModel::set_profile_prefix(const std::string &prefix)
{
    profile_prefix_ = prefix.empty() ? std::string("stage1") : prefix;
}

void MdxVocalModel::unload()
{
    impl_.reset();
}

bool MdxVocalModel::run(const std::vector<float> &input, std::vector<float> &output,
                        std::string &error)
{
    const auto t0 = std::chrono::steady_clock::now();
    profile_count(profile_prefix_ + "_infer_calls");
    if (!impl_)
    {
        error = "Vocal separation model is not loaded";
        return false;
    }
    const MdxMeta &meta = impl_->meta;
    const size_t D = (size_t)meta.dim_f * (size_t)meta.dim_t;
    if (input.size() < D * 4)
    {
        error = "Vocal separation input has the wrong size";
        return false;
    }
    try
    {
        std::vector<float> in_buf(input.begin(), input.begin() + (ptrdiff_t)(D * 4));
        if (std::fabs(impl_->scale - 1.0f) > 1e-4f)
            for (float &v : in_buf)
                v *= impl_->scale;
        const std::array<int64_t, 4> in_shape = {1, 4, meta.dim_f, meta.dim_t};
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<Ort::Value> inputs;
        inputs.push_back(Ort::Value::CreateTensor<float>(
            mem, in_buf.data(), in_buf.size(), in_shape.data(), in_shape.size()));
        std::vector<Ort::Value> outs = impl_->session->Run(
            Ort::RunOptions{nullptr}, impl_->input_names.data(), inputs.data(),
            inputs.size(), impl_->output_names.data(), 1);
        if (outs.empty() || !outs[0].IsTensor())
        {
            error = "Vocal separation model returned no tensor";
            return false;
        }
        auto info = outs[0].GetTensorTypeAndShapeInfo();
        const auto shape = info.GetShape();
        const size_t total = info.GetElementCount();
        const float *data = outs[0].GetTensorData<float>();
        const size_t channels = total / std::max<size_t>(1, D);
        output.assign(D * 4, 0.0f);
        if (channels >= 4)
        {
            std::copy(data, data + (ptrdiff_t)(D * 4), output.begin());
        }
        else if (channels == 2 && total >= D * 2)
        {
            // Mono complex output: mirror to left/right so the consumer sees
            // the standard four-channel layout.
            for (size_t i = 0; i < D; ++i)
            {
                output[i] = data[i];
                output[D + i] = data[D + i];
                output[2 * D + i] = data[i];
                output[3 * D + i] = data[D + i];
            }
        }
        else if (channels == 1)
        {
            // Magnitude-style output: put it on the real part of both channels.
            for (size_t i = 0; i < D; ++i)
            {
                output[i] = data[i];
                output[2 * D + i] = data[i];
            }
        }
        else
        {
            std::copy(data, data + (ptrdiff_t)std::min(total, D * 4), output.begin());
        }
        if (std::fabs(impl_->scale - 1.0f) > 1e-4f)
            for (float &v : output)
                v /= impl_->scale;
    }
    catch (const std::exception &e)
    {
        error = std::string("Vocal separation inference failed: ") + e.what();
        return false;
    }
    profile_add(profile_prefix_ + "_infer",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                    .count());
    return true;
}

struct CtcOnnxModel::Impl : OrtSessionState
{
};

CtcOnnxModel::CtcOnnxModel() = default;
CtcOnnxModel::~CtcOnnxModel() = default;

bool CtcOnnxModel::load(const std::string &model_path, const std::string &ep, int threads,
                        std::string &error, int device_id,
                        int64_t fixed_sequence_samples)
{
    const auto t0 = std::chrono::steady_clock::now();
    auto impl = std::make_unique<Impl>();
    if (!create_session(model_path, ep, threads, device_id, *impl, error,
                        fixed_sequence_samples))
        return false;
    impl_ = std::move(impl);
    profile_add("stage2_load",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                    .count());
    return true;
}

int64_t CtcOnnxModel::fixed_sequence_samples() const
{
    return impl_ ? impl_->fixed_sequence_length : 0;
}

void CtcOnnxModel::unload()
{
    impl_.reset();
}

bool CtcOnnxModel::infer(const std::vector<float> &samples_16k, std::vector<float> &logits,
                         int &frames, int &vocab_size, std::string &error)
{
    const auto t0 = std::chrono::steady_clock::now();
    profile_count("stage2_infer_calls");
    const size_t input_samples = samples_16k.size();
    logits.clear();
    frames = 0;
    vocab_size = 0;
    if (!impl_)
    {
        error = "CTC aligner model is not loaded";
        return false;
    }
    if (samples_16k.empty())
    {
        error = "No audio samples for CTC inference";
        return false;
    }
    try
    {
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const int64_t n = (int64_t)samples_16k.size();
        const std::array<int64_t, 2> shape = {1, n};
        std::vector<float> audio = samples_16k;
        std::vector<Ort::Value> inputs;
        inputs.push_back(Ort::Value::CreateTensor<float>(
            mem, audio.data(), audio.size(), shape.data(), shape.size()));
        std::vector<int64_t> mask;
        if (impl_->input_names.size() >= 2)
        {
            const int64_t v = 1;
            mask.assign((size_t)n, v);
            const bool int64_input =
                impl_->input_types.size() < 2 ||
                impl_->input_types[1] == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
            if (int64_input)
                inputs.push_back(Ort::Value::CreateTensor<int64_t>(
                    mem, mask.data(), mask.size(), shape.data(), shape.size()));
        }
        std::vector<Ort::Value> outs = impl_->session->Run(
            Ort::RunOptions{nullptr}, impl_->input_names.data(), inputs.data(),
            inputs.size(), impl_->output_names.data(), 1);
        if (outs.empty() || !outs[0].IsTensor())
        {
            error = "CTC model returned no tensor";
            return false;
        }
        auto info = outs[0].GetTensorTypeAndShapeInfo();
        const auto oshape = info.GetShape();
        const size_t total = info.GetElementCount();
        const float *data = outs[0].GetTensorData<float>();
        if (oshape.size() == 3)
        {
            frames = (int)oshape[1];
            vocab_size = (int)oshape[2];
        }
        else if (oshape.size() == 2)
        {
            frames = (int)oshape[0];
            vocab_size = (int)oshape[1];
        }
        else if (oshape.size() == 1 && vocab_size > 0)
        {
            frames = total / (size_t)vocab_size;
        }
        else
        {
            error = "Unexpected CTC model output shape";
            return false;
        }
        if (frames <= 0 || vocab_size <= 0 ||
            (size_t)frames * (size_t)vocab_size > total)
        {
            error = "CTC model output has invalid dimensions";
            return false;
        }
        logits.assign(data, data + (ptrdiff_t)((size_t)frames * (size_t)vocab_size));
    }
    catch (const std::exception &e)
    {
        error = std::string("CTC inference failed: ") + e.what();
        return false;
    }
    const double call_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    profile_add("stage2_infer", call_sec);
    if (ort_verbose())
    {
        std::fprintf(stderr,
                     "[timing] stage2_infer_call samples=%zu frames=%d vocab=%d sec=%.3f\n",
                     input_samples, frames, vocab_size, call_sec);
        std::fflush(stderr);
    }
    return true;
}
#else // !CROSSFADE_ENABLE_ONNX_SYNC
struct MdxVocalModel::Impl
{
};
struct CtcOnnxModel::Impl
{
};
MdxVocalModel::MdxVocalModel() = default;
MdxVocalModel::~MdxVocalModel() = default;
void MdxVocalModel::set_profile_prefix(const std::string &prefix)
{
    profile_prefix_ = prefix.empty() ? std::string("stage1") : prefix;
}
bool MdxVocalModel::load(const std::string &, const MdxMeta &, const std::string &, int,
                         std::string &error, int)
{
    error = "ONNX Runtime support is not enabled in this build (configure with "
            "-DCROSSFADE_ENABLE_ONNX_SYNC=ON)";
    return false;
}
void MdxVocalModel::unload()
{
}
bool MdxVocalModel::run(const std::vector<float> &, std::vector<float> &, std::string &error)
{
    error = "ONNX Runtime support is not enabled in this build";
    return false;
}
CtcOnnxModel::CtcOnnxModel() = default;
CtcOnnxModel::~CtcOnnxModel() = default;
bool CtcOnnxModel::load(const std::string &, const std::string &, int, std::string &error,
                        int, int64_t)
{
    error = "ONNX Runtime support is not enabled in this build (configure with "
            "-DCROSSFADE_ENABLE_ONNX_SYNC=ON)";
    return false;
}
int64_t CtcOnnxModel::fixed_sequence_samples() const
{
    return 0;
}
void CtcOnnxModel::unload()
{
}
bool CtcOnnxModel::infer(const std::vector<float> &, std::vector<float> &, int &, int &,
                         std::string &error)
{
    error = "ONNX Runtime support is not enabled in this build";
    return false;
}
#endif

} // namespace align
