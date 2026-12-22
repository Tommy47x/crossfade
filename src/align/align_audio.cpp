#include "align_audio.h"
#include "align_cache.h"
#include "align_fft.h"
#include "align_profile.h"
#include "paths.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#ifdef P100_WINDOWS
#include "win_process.h"
#else
#include <unistd.h>
#endif

namespace align
{
namespace
{
constexpr double kPi = 3.14159265358979323846;

std::string shell_quote(const std::string &s)
{
#ifdef P100_WINDOWS
    if (!s.empty() && s.find_first_of(" \t\n\v\"&|<>()^") == std::string::npos)
        return s;
    std::string out = "\"";
    for (char c : s)
    {
        if (c == '"')
            out += "\\\"";
        else
            out += c;
    }
    return out + "\"";
#else
    std::string out = "'";
    for (char c : s)
    {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    return out + "'";
#endif
}

std::string find_ffmpeg()
{
    if (const char *env = std::getenv("P100_FFMPEG"))
        if (*env)
            return env;
#ifdef P100_WINDOWS
    const char *exe = "ffmpeg.exe";
#else
    const char *exe = "ffmpeg";
#endif
    auto works = [](const std::string &path) {
        const std::string cmd = shell_quote(path) + " -version" +
#ifdef P100_WINDOWS
                                " >NUL 2>&1";
#else
                                " >/dev/null 2>&1";
#endif
        return std::system(cmd.c_str()) == 0;
    };
    static std::string cached;
    if (!cached.empty())
        return cached;
    if (works(exe))
    {
        cached = exe;
        return cached;
    }
    const std::string exe_dir = p100_exe_dir();
    const std::vector<std::string> candidates = {
        exe_dir + "/" + exe,
        exe_dir + "/../" + exe,
        exe_dir + "/../../" + exe,
    };
    std::error_code ec;
    for (const std::string &c : candidates)
        if (std::filesystem::is_regular_file(c, ec) && works(c))
        {
            cached = c;
            return cached;
        }
    cached = exe;
    return cached;
}

std::string join_args(const std::vector<std::string> &args)
{
    std::string cmd;
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i)
            cmd += ' ';
        cmd += shell_quote(args[i]);
    }
    return cmd;
}

bool run_capture(const std::string &command, std::string &output, int &exit_code)
{
    output.clear();
#ifdef P100_WINDOWS
    exit_code = winproc::system_hidden_capture(command, output);
#else
    FILE *pipe = popen((command + " 2>&1").c_str(), "r");
    if (!pipe)
    {
        exit_code = -1;
        return false;
    }
    char buf[2048];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), pipe)) > 0)
        output.append(buf, n);
    exit_code = pclose(pipe);
#endif
    return true;
}

int run_silent(const std::vector<std::string> &args)
{
    const std::string cmd = join_args(args);
#ifdef P100_WINDOWS
    return winproc::system_hidden(cmd);
#else
    return std::system(cmd.c_str());
#endif
}

std::string unique_temp_path(const std::string &dir, const char *tag)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef P100_WINDOWS
    const long pid = _getpid();
    const char *sep = "\\";
#else
    const long pid = (long)getpid();
    const char *sep = "/";
#endif
    return dir + sep + tag + "_" + std::to_string(pid) + "_" + std::to_string(now) + ".f32";
}

bool read_raw_bytes(const std::string &path, std::string &out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    in.seekg(0, std::ios::end);
    const auto sz = in.tellg();
    if (sz <= 0)
        return false;
    in.seekg(0, std::ios::beg);
    out.resize((size_t)sz);
    in.read(out.data(), sz);
    return (bool)in;
}

void write_le_u16(std::vector<unsigned char> &b, uint16_t v)
{
    b.push_back((unsigned char)(v & 0xFF));
    b.push_back((unsigned char)((v >> 8) & 0xFF));
}

class StereoMonoReader
{
public:
    StereoMonoReader(const std::string &raw_path, uint64_t total_frames)
        : in_(raw_path, std::ios::binary), total_(total_frames)
    {
    }

    float get(long long index)
    {
        if (index < 0 || (uint64_t)index >= total_)
            return 0.0f;
        ensure(index);
        if (index < start_ || index >= start_ + (long long)buffer_.size())
            return 0.0f;
        return buffer_[(size_t)(index - start_)];
    }

private:
    void ensure(long long index)
    {
        if (index >= start_ && index < start_ + (long long)buffer_.size())
            return;
        while (start_ + (long long)buffer_.size() <= index && start_ + (long long)buffer_.size() < (long long)total_)
        {
            const size_t want = 8192;
            std::vector<float> interleaved(want * 2);
            in_.read(reinterpret_cast<char *>(interleaved.data()),
                     (std::streamsize)(interleaved.size() * sizeof(float)));
            const size_t got = (size_t)in_.gcount() / (sizeof(float) * 2);
            for (size_t i = 0; i < got; ++i)
                buffer_.push_back(0.5f * (interleaved[i * 2] + interleaved[i * 2 + 1]));
            if (got == 0)
                break;
        }
    }

public:
    void trim_before(long long min_index)
    {
        if (min_index <= start_ + 32768)
            return;
        const long long drop = min_index - 32768 - start_;
        if (drop <= 0)
            return;
        const size_t n = (size_t)std::min<long long>(drop, (long long)buffer_.size());
        buffer_.erase(buffer_.begin(), buffer_.begin() + (ptrdiff_t)n);
        start_ += (long long)n;
    }

private:
    std::ifstream in_;
    uint64_t total_ = 0;
    std::deque<float> queue_;
    std::vector<float> buffer_;
    long long start_ = 0;
};

class SincResampler
{
public:
    SincResampler(int in_rate, int out_rate)
        : in_rate_(in_rate), out_rate_(out_rate), cutoff_(std::min(1.0, (double)out_rate / (double)in_rate))
    {
        kernel_.resize((size_t)kPhases * (size_t)(kHalf * 2));
        for (int ph = 0; ph < kPhases; ++ph)
        {
            const double frac = (double)ph / (double)kPhases;
            double sum = 0.0;
            for (int k = 0; k < kHalf * 2; ++k)
            {
                const double offset = (double)(k - kHalf + 1) - frac;
                const double x = offset;
                double w = 0.0;
                if (std::fabs(x) <= (double)kHalf)
                    w = 0.5 + 0.5 * std::cos(kPi * x / (double)kHalf);
                double sinc = 1.0;
                if (std::fabs(x) > 1e-9)
                {
                    const double a = kPi * cutoff_ * x;
                    sinc = std::sin(a) / a;
                }
                const double v = cutoff_ * sinc * w;
                kernel_[(size_t)ph * (size_t)(kHalf * 2) + (size_t)k] = (float)v;
                sum += v;
            }
            if (std::fabs(sum) > 1e-9)
                for (int k = 0; k < kHalf * 2; ++k)
                    kernel_[(size_t)ph * (size_t)(kHalf * 2) + (size_t)k] /= (float)sum;
        }
    }

    std::vector<float> resample(const std::string &raw_stereo_441,
                                uint64_t input_frames)
    {
        const size_t out_n = (size_t)std::llround((double)input_frames * (double)out_rate_ / (double)in_rate_);
        std::vector<float> out(out_n, 0.0f);
        StereoMonoReader reader(raw_stereo_441, input_frames);
        const double step = (double)in_rate_ / (double)out_rate_;
        for (size_t n = 0; n < out_n; ++n)
        {
            const double t = (double)n * step;
            const long long idx = (long long)std::floor(t);
            const double frac = t - (double)idx;
            const int phase = std::min(kPhases - 1, (int)(frac * kPhases));
            const float *kern = &kernel_[(size_t)phase * (size_t)(kHalf * 2)];
            double acc = 0.0;
            for (int k = 0; k < kHalf * 2; ++k)
            {
                const long long src = idx + (long long)(k - kHalf + 1);
                acc += (double)reader.get(src) * (double)kern[k];
            }
            out[n] = (float)acc;
            if ((n & 0x3FFF) == 0)
                reader.trim_before(idx - kHalf - 8);
        }
        return out;
    }

private:
    static constexpr int kPhases = 512;
    static constexpr int kHalf = 16;
    int in_rate_;
    int out_rate_;
    double cutoff_;
    std::vector<float> kernel_;
};

} // namespace

bool probe_audio_duration(const std::string &audio_path, double &duration_sec,
                          std::string &error)
{
    duration_sec = 0.0;
    error.clear();
    if (audio_path.empty())
    {
        error = "Missing audio path";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(audio_path, ec))
    {
        error = "Audio file not found: " + audio_path;
        return false;
    }
    const std::string ffmpeg = find_ffmpeg();
    std::string output;
    int code = 0;
    run_capture(shell_quote(ffmpeg) + " -hide_banner -i " + shell_quote(audio_path), output, code);
    const size_t at = output.find("Duration:");
    if (at == std::string::npos)
    {
        error = "Could not determine audio duration (ffmpeg=" + ffmpeg + ", code=" +
                std::to_string(code) + ", output=" + output.substr(0, 160) + ")";
        return false;
    }
    int h = 0, m = 0, s = 0, frac = 0;
    if (std::sscanf(output.c_str() + at, "Duration: %d:%d:%d.%d", &h, &m, &s, &frac) < 3)
    {
        error = "Could not parse audio duration";
        return false;
    }
    duration_sec = (double)h * 3600.0 + (double)m * 60.0 + (double)s +
                   (frac >= 100 ? (double)frac / 1000.0
                                : frac >= 10 ? (double)frac / 100.0 : (double)frac / 10.0);
    if (duration_sec <= 0.0)
    {
        error = "Audio duration is zero";
        return false;
    }
    return true;
}

bool decode_mono_16k(const std::string &audio_path, std::vector<float> &samples,
                     std::string &error)
{
    samples.clear();
    error.clear();
    const std::string tmp = unique_temp_path(default_align_cache_dir() + "/tmp", "mono16");
    const std::string ffmpeg = find_ffmpeg();
    const int code = run_silent({
        ffmpeg, "-v", "error", "-y", "-i", audio_path, "-vn", "-map_metadata", "-1",
        "-acodec", "pcm_f32le", "-f", "f32le", "-ac", "1", "-ar", "16000", tmp});
    if (code != 0)
    {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        error = "ffmpeg failed to decode audio";
        return false;
    }
    std::string bytes;
    const bool ok = read_raw_bytes(tmp, bytes);
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (!ok || (bytes.size() % sizeof(float)) != 0 || bytes.empty())
    {
        error = "Decoded audio is empty";
        return false;
    }
    samples.resize(bytes.size() / sizeof(float));
    std::memcpy(samples.data(), bytes.data(), bytes.size());
    return true;
}

void compute_rms_envelope(const std::vector<float> &samples, int hop_samples,
                          std::vector<float> &rms)
{
    rms.clear();
    if (samples.empty() || hop_samples <= 0)
        return;
    const size_t hop = (size_t)hop_samples;
    const size_t count = (samples.size() + hop - 1) / hop;
    rms.resize(count);
    for (size_t i = 0; i < count; ++i)
    {
        const size_t b = i * hop;
        const size_t e = std::min(samples.size(), b + hop);
        double sum = 0.0;
        for (size_t k = b; k < e; ++k)
            sum += (double)samples[k] * (double)samples[k];
        rms[i] = (float)std::sqrt(sum / (double)std::max<size_t>(1, e - b));
    }
}

static bool run_mdx_on_raw_stereo(const std::string &raw_in, uint64_t input_frames,
                                  const std::string &raw_stem,
                                  const std::string &vocal_model_path,
                                  const MdxMeta &meta, const std::string &ep,
                                  int threads,
                                  std::vector<float> &samples_16k,
                                  const std::function<void(int)> &progress,
                                  std::string &error, int device_id,
                                  const std::string &profile_prefix)
{
    samples_16k.clear();
    error.clear();
    MdxVocalModel model;
    model.set_profile_prefix(profile_prefix);
    if (!model.load(vocal_model_path, meta, ep, threads, error, device_id))
    {
        return false;
    }

    const int n_fft = meta.n_fft;
    const int hop = meta.hop_length;
    const int dim_f = meta.dim_f;
    const int dim_t = meta.dim_t;
    const int bins = n_fft / 2 + 1;
    const int copy_bins = std::min(dim_f, bins);
    const int overlap_frames = std::max(1, dim_t / 4);
    const int step_frames = std::max(1, dim_t - overlap_frames);
    const int chunk_len = (dim_t - 1) * hop + n_fft;
    const int step_samples = step_frames * hop;
    const int fade_len = std::max(1, chunk_len - step_samples);
    const uint64_t total_frames = input_frames / (uint64_t)hop + 1;

    std::vector<float> window((size_t)n_fft);
    for (int i = 0; i < n_fft; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)std::max(1, n_fft - 1));
        window[(size_t)i] = (float)w;
    }
    FftPlan plan((size_t)n_fft);
    std::vector<FftComplex> fft_in((size_t)n_fft), fft_out((size_t)n_fft),
        fft_in_r((size_t)n_fft), fft_out_r((size_t)n_fft);
    std::vector<FftComplex> scratch((size_t)n_fft);

    std::vector<float> spec_in((size_t)4 * dim_f * dim_t, 0.0f);
    std::vector<float> spec_out;
    std::vector<float> local_l((size_t)chunk_len), local_r((size_t)chunk_len);
    std::vector<float> win_sum((size_t)chunk_len);
    std::vector<float> pend_l, pend_r;
    uint64_t written = 0;

    std::ifstream raw(raw_in, std::ios::binary);
    std::ofstream out(raw_stem, std::ios::binary);
    if (!raw || !out)
    {
        error = "Could not open temporary audio files";
        return false;
    }

    int chunks_done = 0;
    int total_chunks = 1;
    if (step_frames > 0 && total_frames > 0)
        total_chunks = (int)((total_frames + (uint64_t)step_frames - 1) / (uint64_t)step_frames);

    for (uint64_t f0 = 0; f0 < total_frames; f0 += (uint64_t)step_frames, ++chunks_done)
    {
        const bool last_chunk = f0 + (uint64_t)dim_t >= total_frames;
        // Read the local raw chunk (zero-padded past EOF).
        const uint64_t start_sample = f0 * (uint64_t)hop;
        std::vector<float> raw_chunk((size_t)chunk_len * 2, 0.0f);
        if (start_sample < input_frames)
        {
            raw.seekg((std::streamoff)(start_sample * 2 * sizeof(float)), std::ios::beg);
            const uint64_t avail = std::min<uint64_t>(chunk_len, input_frames - start_sample);
            raw.read(reinterpret_cast<char *>(raw_chunk.data()),
                     (std::streamsize)(avail * 2 * sizeof(float)));
        }
        std::fill(spec_in.begin(), spec_in.end(), 0.0f);
        for (int j = 0; j < dim_t; ++j)
        {
            const int base = j * hop;
            for (int n = 0; n < n_fft; ++n)
            {
                const float w = window[(size_t)n];
                const int idx = base + n;
                const float l = raw_chunk[(size_t)idx * 2] * w;
                const float r = raw_chunk[(size_t)idx * 2 + 1] * w;
                fft_in[(size_t)n] = FftComplex(l, 0.0);
                fft_in_r[(size_t)n] = FftComplex(r, 0.0);
            }
            plan.transform(fft_in.data(), fft_out.data(), false, scratch);
            plan.transform(fft_in_r.data(), fft_out_r.data(), false, scratch);
            for (int k = 0; k < copy_bins; ++k)
            {
                const size_t idx = ((size_t)k * dim_t) + (size_t)j;
                spec_in[0 * (size_t)dim_f * dim_t + idx] = (float)fft_out[(size_t)k].real();
                spec_in[1 * (size_t)dim_f * dim_t + idx] = (float)fft_out[(size_t)k].imag();
                spec_in[2 * (size_t)dim_f * dim_t + idx] = (float)fft_out_r[(size_t)k].real();
                spec_in[3 * (size_t)dim_f * dim_t + idx] = (float)fft_out_r[(size_t)k].imag();
            }
        }
        if (!model.run(spec_in, spec_out, error))
        {
            return false;
        }
        if (spec_out.size() != spec_in.size())
            spec_out.resize(spec_in.size(), 0.0f);
        if (meta.output_is_instrumental)
        {
            for (size_t i = 0; i < spec_in.size(); ++i)
                spec_out[i] = spec_in[i] - spec_out[i];
        }
        std::fill(local_l.begin(), local_l.end(), 0.0f);
        std::fill(local_r.begin(), local_r.end(), 0.0f);
        std::fill(win_sum.begin(), win_sum.end(), 0.0f);
        for (int j = 0; j < dim_t; ++j)
        {
            std::fill(fft_in.begin(), fft_in.end(), FftComplex(0.0, 0.0));
            std::fill(fft_in_r.begin(), fft_in_r.end(), FftComplex(0.0, 0.0));
            for (int k = 0; k < copy_bins; ++k)
            {
                const size_t idx = ((size_t)k * dim_t) + (size_t)j;
                fft_in[(size_t)k] = FftComplex(
                    spec_out[0 * (size_t)dim_f * dim_t + idx],
                    spec_out[1 * (size_t)dim_f * dim_t + idx]);
                fft_in_r[(size_t)k] = FftComplex(
                    spec_out[2 * (size_t)dim_f * dim_t + idx],
                    spec_out[3 * (size_t)dim_f * dim_t + idx]);
            }
            plan.transform(fft_in.data(), fft_out.data(), true, scratch);
            plan.transform(fft_in_r.data(), fft_out_r.data(), true, scratch);
            const int base = j * hop;
            for (int n = 0; n < n_fft; ++n)
            {
                const float w = window[(size_t)n];
                const size_t idx = (size_t)(base + n);
                local_l[idx] += (float)fft_out[(size_t)n].real() * w;
                local_r[idx] += (float)fft_out_r[(size_t)n].real() * w;
                win_sum[idx] += w * w;
            }
        }
        // Fade weights: complementary ramps over the chunk overlap region.
        for (int i = 0; i < chunk_len; ++i)
        {
            float weight = 1.0f;
            if (f0 > 0 && i < fade_len)
                weight *= (float)(i + 1) / (float)fade_len;
            if (!last_chunk && i >= chunk_len - fade_len)
                weight *= (float)(chunk_len - i) / (float)fade_len;
            const float inv_sum = win_sum[(size_t)i] > 1e-7f ? 1.0f / win_sum[(size_t)i] : 0.0f;
            local_l[(size_t)i] *= weight * inv_sum;
            local_r[(size_t)i] *= weight * inv_sum;
        }
        // Overlap-add with the retained tail from the previous chunk.
        const size_t prev_len = std::min(pend_l.size(), (size_t)chunk_len);
        for (size_t i = 0; i < prev_len; ++i)
        {
            local_l[i] += pend_l[i];
            local_r[i] += pend_r[i];
        }
        const uint64_t remaining = input_frames > written ? input_frames - written : 0;
        const size_t write_count = last_chunk
                                       ? (size_t)std::min<uint64_t>(chunk_len, remaining)
                                       : (size_t)std::min<uint64_t>(step_samples, remaining);
        if (write_count > 0)
        {
            std::vector<float> interleaved(write_count * 2);
            for (size_t i = 0; i < write_count; ++i)
            {
                interleaved[i * 2] = local_l[i];
                interleaved[i * 2 + 1] = local_r[i];
            }
            out.write(reinterpret_cast<const char *>(interleaved.data()),
                      (std::streamsize)(interleaved.size() * sizeof(float)));
            written += write_count;
        }
        if (last_chunk)
        {
            pend_l.clear();
            pend_r.clear();
            break;
        }
        pend_l.assign(local_l.begin() + (ptrdiff_t)write_count, local_l.end());
        pend_r.assign(local_r.begin() + (ptrdiff_t)write_count, local_r.end());
        if (progress)
            progress(total_chunks > 0 ? std::min(99, chunks_done * 100 / total_chunks) : 0);
    }
    out.close();
    if (written < input_frames)
    {
        // Pad any missing tail with silence to preserve the full duration.
        const size_t pad = (size_t)(input_frames - written);
        std::vector<float> zeros(pad * 2, 0.0f);
        std::ofstream patcher(raw_stem, std::ios::binary | std::ios::app);
        patcher.write(reinterpret_cast<const char *>(zeros.data()),
                      (std::streamsize)(zeros.size() * sizeof(float)));
    }
    if (progress)
        progress(100);

    SincResampler resampler(44100, kAlignSampleRate);
    samples_16k = resampler.resample(raw_stem, input_frames);
    return true;
}

bool separate_vocals_to_16k_mono(const std::string &audio_path,
                                 const std::string &vocal_model_path,
                                 const MdxMeta &meta,
                                 const std::string &ep, int threads,
                                 const std::string &tmp_dir,
                                 std::vector<float> &samples_16k,
                                 const std::function<void(int)> &progress,
                                 std::string &error, int device_id,
                                 const std::string &profile_prefix)
{
    samples_16k.clear();
    error.clear();
    double duration = 0.0;
    if (!probe_audio_duration(audio_path, duration, error))
        return false;
    if (duration > kMaxAudioSeconds)
    {
        error = "Audio is too long for local auto-sync (max 30 minutes). Use a shorter excerpt.";
        return false;
    }
    const std::string raw_in = unique_temp_path(tmp_dir, "stereo44in");
    const std::string raw_stem = unique_temp_path(tmp_dir, "stereo44stem");
    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove(raw_in, ec);
        std::filesystem::remove(raw_stem, ec);
    };
    const std::string ffmpeg = find_ffmpeg();
    const auto dec_t0 = std::chrono::steady_clock::now();
    const int dec_code = run_silent({
        ffmpeg, "-v", "error", "-y", "-i", audio_path, "-vn", "-map_metadata", "-1",
        "-acodec", "pcm_f32le", "-f", "f32le", "-ac", "2", "-ar", "44100", raw_in});
    profile_add("decode",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - dec_t0)
                    .count());
    if (dec_code != 0)
    {
        cleanup();
        error = "ffmpeg failed to decode audio for vocal separation";
        return false;
    }
    uint64_t input_frames = 0;
    {
        std::error_code ec;
        const auto bytes = std::filesystem::file_size(raw_in, ec);
        if (ec || bytes < 8)
        {
            cleanup();
            error = "Decoded audio is empty";
            return false;
        }
        input_frames = bytes / (2 * sizeof(float));
    }
    const bool ok = run_mdx_on_raw_stereo(raw_in, input_frames, raw_stem,
                                          vocal_model_path, meta, ep, threads,
                                          samples_16k, progress, error, device_id,
                                          profile_prefix);
    cleanup();
    return ok;
}

bool separate_stem_to_16k_mono(const std::vector<float> &stem_16k,
                               const std::string &stem_model_path,
                               const MdxMeta &meta,
                               const std::string &ep, int threads,
                               const std::string &tmp_dir,
                               std::vector<float> &lead_16k,
                               const std::function<void(int)> &progress,
                               std::string &error, int device_id,
                               const std::string &profile_prefix)
{
    lead_16k.clear();
    error.clear();
    if (stem_16k.empty())
    {
        error = "No vocal stem to split into lead/backing";
        return false;
    }
    const std::string raw_in = unique_temp_path(tmp_dir, "stereo44in");
    const std::string raw_stem = unique_temp_path(tmp_dir, "stereo44stem");
    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove(raw_in, ec);
        std::filesystem::remove(raw_stem, ec);
    };
    // Upsample the cached 16 kHz mono vocal stem to the model's 44.1 kHz stereo
    // input with linear interpolation; the MDX STFT/ISTFT runner itself is the
    // exact same one used by Stage 1.
    const uint64_t input_frames =
        (uint64_t)std::max<size_t>(1, (size_t)std::llround((double)stem_16k.size() * 44100.0 /
                                                           (double)kAlignSampleRate));
    {
        std::ofstream out(raw_in, std::ios::binary);
        if (!out)
        {
            error = "Could not open temporary stem input";
            return false;
        }
        const double step = (double)kAlignSampleRate / 44100.0;
        std::vector<float> interleaved(4096 * 2);
        for (uint64_t f = 0; f < input_frames; f += 4096)
        {
            const size_t n = (size_t)std::min<uint64_t>(4096, input_frames - f);
            for (size_t i = 0; i < n; ++i)
            {
                const double src = (double)(f + i) * step;
                const size_t i0 = (size_t)std::floor(src);
                const double frac = src - (double)i0;
                const size_t i1 = std::min(stem_16k.size() - 1, i0 + 1);
                const float v = i0 < stem_16k.size()
                                    ? (float)((1.0 - frac) * (double)stem_16k[i0] +
                                              frac * (double)stem_16k[i1])
                                    : 0.0f;
                interleaved[i * 2] = v;
                interleaved[i * 2 + 1] = v;
            }
            out.write(reinterpret_cast<const char *>(interleaved.data()),
                      (std::streamsize)(n * 2 * sizeof(float)));
        }
    }
    const bool ok = run_mdx_on_raw_stereo(raw_in, input_frames, raw_stem,
                                          stem_model_path, meta, ep, threads,
                                          lead_16k, progress, error, device_id,
                                          profile_prefix);
    cleanup();
    return ok;
}

} // namespace align
