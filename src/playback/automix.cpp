#include "playback/automix.h"

#include "align/align_audio.h"
#include "align/align_cache.h"
#include "align/align_fft.h"
#include "align/align_onnx.h"
#include "atomic_file.h"
#include "json_value.h"
#include "paths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>

#ifdef CROSSFADE_ENABLE_ONNX_SYNC
#include <onnxruntime_cxx_api.h>
#endif

namespace automix
{
namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr int kSampleRate = 16000;
constexpr double kHighBeatConfidence = 0.45;

std::string json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
                out.push_back((char)c);
        }
    }
    return out;
}

std::string read_all(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

void append_double_array(std::string &out, const std::vector<double> &v)
{
    out += "[";
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i)
            out += ",";
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.5f", v[i]);
        out += buf;
    }
    out += "]";
}

void append_float_array(std::string &out, const std::vector<float> &v)
{
    out += "[";
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i)
            out += ",";
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.4f", (double)v[i]);
        out += buf;
    }
    out += "]";
}

void read_double_array(const jsonv::Value &root, const char *key,
                       std::vector<double> &out)
{
    out.clear();
    const jsonv::Value &v = root.get(key);
    if (!v.is_array())
        return;
    for (const jsonv::Value &it : v.items())
        out.push_back(it.as_double(0.0));
}

void read_float_array(const jsonv::Value &root, const char *key,
                      std::vector<float> &out)
{
    out.clear();
    const jsonv::Value &v = root.get(key);
    if (!v.is_array())
        return;
    for (const jsonv::Value &it : v.items())
        out.push_back((float)it.as_double(0.0));
}

double clampd(double v, double lo, double hi)
{
    return std::max(lo, std::min(hi, v));
}

// ---- key estimation ----
struct KeyResult
{
    std::string key;
    std::string camelot;
};

KeyResult estimate_key(const std::vector<float> &samples, double start_sec, double end_sec)
{
    KeyResult out;
    const size_t n = samples.size();
    const size_t start = std::min(n, (size_t)std::max(0.0, start_sec * kSampleRate));
    const size_t end = std::min(n, (size_t)std::max(0.0, end_sec * kSampleRate));
    if (end <= start + 2048)
    {
        out.key = "C major";
        out.camelot = "8B";
        return out;
    }
    std::array<double, 12> chroma{};
    const int fft_n = 2048;
    const int hop = 1024;
    align::FftPlan plan((size_t)fft_n);
    std::vector<align::FftComplex> in((size_t)fft_n), fft_out((size_t)fft_n),
        scratch((size_t)fft_n);
    std::vector<double> window((size_t)fft_n);
    for (int i = 0; i < fft_n; ++i)
        window[(size_t)i] = 0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)(fft_n - 1));
    const size_t frames = (end - start) / (size_t)hop;
    const size_t stride = frames > 3000 ? frames / 3000 : 1;
    for (size_t fi = 0; fi < frames; fi += stride)
    {
        const size_t base = start + fi * (size_t)hop;
        if (base + (size_t)fft_n > n)
            break;
        for (int i = 0; i < fft_n; ++i)
            in[(size_t)i] = align::FftComplex((double)samples[base + (size_t)i] *
                                                  window[(size_t)i],
                                              0.0);
        plan.transform(in.data(), fft_out.data(), false, scratch);
        for (int b = 8; b < fft_n / 2; ++b)
        {
            const double freq = (double)b * (double)kSampleRate / (double)fft_n;
            if (freq < 55.0 || freq > 5000.0)
                continue;
            const double mag2 = std::norm(fft_out[(size_t)b]);
            if (mag2 <= 1e-9)
                continue;
            const double midi = 69.0 + 12.0 * std::log2(freq / 440.0);
            const int note = (int)std::lround(midi);
            int pc = note % 12;
            if (pc < 0)
                pc += 12;
            chroma[(size_t)pc] += mag2;
        }
    }
    double sum = 0.0;
    for (double v : chroma)
        sum += v;
    if (sum <= 1e-9)
    {
        out.key = "C major";
        out.camelot = "8B";
        return out;
    }
    for (double &v : chroma)
        v /= sum;

    static const double major_profile[12] = {6.35, 2.23, 3.48, 2.33, 4.38, 4.09,
                                             2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
    static const double minor_profile[12] = {6.33, 2.68, 3.52, 5.38, 2.60, 3.53,
                                             2.54, 4.75, 3.98, 2.69, 3.34, 3.17};
    static const char *names[12] = {"C", "C#", "D", "Eb", "E", "F",
                                    "F#", "G", "Ab", "A", "Bb", "B"};
    static const int major_camelot[12] = {8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1};
    static const int minor_camelot[12] = {5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10};
    double best_score = -1e9;
    int best_tonic = 0;
    bool best_minor = false;
    for (int tonic = 0; tonic < 12; ++tonic)
    {
        for (int mode = 0; mode < 2; ++mode)
        {
            const double *profile = mode == 0 ? major_profile : minor_profile;
            double dot = 0.0, aa = 0.0, bb = 0.0;
            for (int k = 0; k < 12; ++k)
            {
                const double x = chroma[(size_t)((tonic + k) % 12)];
                const double y = profile[k];
                dot += x * y;
                aa += x * x;
                bb += y * y;
            }
            const double corr = dot / (std::sqrt(aa * bb) + 1e-12);
            if (corr > best_score)
            {
                best_score = corr;
                best_tonic = tonic;
                best_minor = mode == 1;
            }
        }
    }
    out.key = std::string(names[best_tonic]) + (best_minor ? " minor" : " major");
    out.camelot = std::to_string(best_minor ? minor_camelot[best_tonic]
                                            : major_camelot[best_tonic]) +
                  (best_minor ? "A" : "B");
    return out;
}

// ---- tempo / onset estimation ----
struct TempoResult
{
    double bpm = 0.0;
    double confidence = 0.0;
    std::vector<double> beats;
    std::vector<double> downbeats;
};

TempoResult estimate_tempo(const std::vector<float> &samples, double trim_start,
                           double trim_end, double duration)
{
    TempoResult out;
    const int n = (int)samples.size();
    if (n < 2048)
        return out;
    const int fft_n = 1024;
    const int hop = 512; // 32 ms
    const double hop_sec = (double)hop / (double)kSampleRate;
    align::FftPlan plan((size_t)fft_n);
    std::vector<align::FftComplex> in((size_t)fft_n), fft_out((size_t)fft_n),
        scratch((size_t)fft_n);
    std::vector<double> window((size_t)fft_n);
    for (int i = 0; i < fft_n; ++i)
        window[(size_t)i] = 0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)(fft_n - 1));
    const int frames = n / hop;
    std::vector<double> onset((size_t)std::max(0, frames), 0.0);
    std::vector<double> prev_mag((size_t)fft_n / 2, 0.0);
    for (int f = 0; f < frames; ++f)
    {
        const int base = f * hop;
        for (int i = 0; i < fft_n; ++i)
        {
            const int idx = base + i;
            const double s = idx < n ? (double)samples[(size_t)idx] : 0.0;
            in[(size_t)i] = align::FftComplex(s * window[(size_t)i], 0.0);
        }
        plan.transform(in.data(), fft_out.data(), false, scratch);
        double flux = 0.0;
        for (int b = 1; b < fft_n / 2; ++b)
        {
            const double mag = std::abs(fft_out[(size_t)b]);
            const double d = mag - prev_mag[(size_t)b];
            if (d > 0.0)
                flux += d;
            prev_mag[(size_t)b] = mag;
        }
        onset[(size_t)f] = flux;
    }
    double max_flux = 0.0;
    for (double v : onset)
        max_flux = std::max(max_flux, v);
    if (max_flux <= 1e-9)
        return out;
    // Local mean removal + normalization.
    for (int i = 0; i < frames; ++i)
    {
        double m = 0.0;
        int cnt = 0;
        for (int k = -8; k <= 8; ++k)
        {
            const int j = i + k;
            if (j >= 0 && j < frames)
            {
                m += onset[(size_t)j];
                ++cnt;
            }
        }
        onset[(size_t)i] = std::max(0.0, onset[(size_t)i] - m / std::max(1, cnt));
    }
    double norm = 0.0;
    for (double v : onset)
        norm = std::max(norm, v);
    if (norm <= 1e-9)
        return out;
    for (double &v : onset)
        v /= norm;

    // Autocorrelation over 60..190 BPM lags.
    const int min_lag = std::max(1, (int)std::floor(60.0 / 190.0 / hop_sec));
    const int max_lag = std::min(frames - 2, (int)std::ceil(60.0 / 60.0 / hop_sec));
    int best_lag = -1;
    double best_corr = 0.0;
    for (int lag = min_lag; lag <= max_lag; ++lag)
    {
        double dot = 0.0, aa = 0.0, bb = 0.0;
        for (int i = 0; i + lag < frames; ++i)
        {
            const double a = onset[(size_t)i];
            const double b = onset[(size_t)(i + lag)];
            dot += a * b;
            aa += a * a;
            bb += b * b;
        }
        const double corr = dot / (std::sqrt(aa * bb) + 1e-12);
        // Small harmonic support for 2x period helps half-time tracks.
        double corr2 = 0.0;
        if (lag * 2 < frames)
        {
            double d2 = 0, a2 = 0, b2 = 0;
            for (int i = 0; i + lag * 2 < frames; ++i)
            {
                const double a = onset[(size_t)i];
                const double b = onset[(size_t)(i + lag * 2)];
                d2 += a * b;
                a2 += a * a;
                b2 += b * b;
            }
            corr2 = d2 / (std::sqrt(a2 * b2) + 1e-12);
        }
        const double score = corr + 0.35 * corr2;
        if (score > best_corr)
        {
            best_corr = score;
            best_lag = lag;
        }
    }
    if (best_lag <= 0)
        return out;
    double bpm = 60.0 / ((double)best_lag * hop_sec);
    // Fold into a musical 90..190 BPM octave. Autocorrelation ties at integer
    // frame lags can pick a half/double-time period; preferring the 90+ range
    // removes the common 60 BPM half-time bias for 120-130 BPM tracks.
    while (bpm < 90.0)
        bpm *= 2.0;
    while (bpm > 190.0)
        bpm /= 2.0;
    out.bpm = bpm;
    out.confidence = clampd(std::max(0.0, best_corr) * 1.4, 0.0, 1.0);
    const double period_frames = 60.0 / bpm / hop_sec;
    if (period_frames < 2.0)
        return out;
    // Find phase by scoring onset envelope at the beat grid.
    double best_phase = 0.0;
    double best_phase_score = -1.0;
    for (double ph = 0.0; ph < period_frames; ph += 0.25)
    {
        double sum = 0.0;
        int cnt = 0;
        for (double fr = ph; fr < frames; fr += period_frames)
        {
            const int i0 = (int)std::floor(fr);
            const double frac = fr - (double)i0;
            if (i0 < 0 || i0 + 1 >= frames)
                continue;
            sum += onset[(size_t)i0] * (1.0 - frac) +
                   onset[(size_t)(i0 + 1)] * frac;
            ++cnt;
        }
        if (cnt > 0)
        {
            const double score = sum / (double)cnt;
            if (score > best_phase_score)
            {
                best_phase_score = score;
                best_phase = ph;
            }
        }
    }
    const double period_sec = 60.0 / bpm;
    const double start_t = std::max(0.0, trim_start);
    double t = (best_phase * hop_sec);
    if (t < start_t)
        t += std::ceil((start_t - t) / period_sec) * period_sec;
    for (; t <= std::min(duration, trim_end); t += period_sec)
        out.beats.push_back(t);
    if (!out.beats.empty())
    {
        int best_bar_phase = 0;
        double best_bar_score = -1.0;
        for (int ph = 0; ph < 4; ++ph)
        {
            double score = 0.0;
            for (size_t i = (size_t)ph; i < out.beats.size(); i += 4)
                score += onset[(size_t)std::min(frames - 1,
                    std::max(0, (int)(out.beats[i] / hop_sec)))];
            if (score > best_bar_score)
            {
                best_bar_score = score;
                best_bar_phase = ph;
            }
        }
        for (size_t i = (size_t)best_bar_phase; i < out.beats.size(); i += 4)
            out.downbeats.push_back(out.beats[i]);
    }
    return out;
}

// ---- optional Beat This! ONNX ----
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
struct BeatOnnxResult
{
    bool ok = false;
    std::vector<double> beats;
    std::vector<double> downbeats;
    std::string error;
};

void peak_pick_beats(const std::vector<float> &logits, int frames, int classes,
                     int class_index, double frame_sec, int min_frames,
                     std::vector<double> &out)
{
    out.clear();
    if (frames <= 0 || classes <= 0 || class_index >= classes)
        return;
    std::vector<float> vals((size_t)frames);
    double mean = 0.0;
    for (int i = 0; i < frames; ++i)
    {
        vals[(size_t)i] = logits[(size_t)i * (size_t)classes + (size_t)class_index];
        mean += vals[(size_t)i];
    }
    mean /= (double)std::max(1, frames);
    double var = 0.0;
    for (float v : vals)
        var += ((double)v - mean) * ((double)v - mean);
    const double sd = std::sqrt(var / (double)std::max(1, frames));
    const double thresh = mean + 0.35 * sd;
    int last = -1000000;
    for (int i = 1; i + 1 < frames; ++i)
    {
        const float v = vals[(size_t)i];
        if (v < thresh || v < vals[(size_t)(i - 1)] || v < vals[(size_t)(i + 1)])
            continue;
        if (i - last < min_frames)
            continue;
        last = i;
        out.push_back((double)i * frame_sec);
    }
}

BeatOnnxResult run_beat_this_onnx(const std::string &model_path,
                                  const std::vector<float> &samples_16k)
{
    BeatOnnxResult res;
    if (model_path.empty())
    {
        res.error = "No beat model path";
        return res;
    }
    try
    {
        // Upsample 16k -> 22.05k linear.
        const double sr_out = 22050.0;
        const size_t out_n = (size_t)std::llround((double)samples_16k.size() * sr_out / 16000.0);
        std::vector<float> audio(out_n, 0.0f);
        const double step = 16000.0 / sr_out;
        for (size_t i = 0; i < out_n; ++i)
        {
            const double src = (double)i * step;
            const size_t i0 = (size_t)src;
            const double fr = src - (double)i0;
            if (i0 + 1 < samples_16k.size())
                audio[i] = (float)((1.0 - fr) * samples_16k[i0] + fr * samples_16k[i0 + 1]);
            else if (i0 < samples_16k.size())
                audio[i] = samples_16k[i0];
        }
        const int fft_n = 2048;
        const int hop = 441; // 20 ms at 22050 = 50 fps
        const int mel_bins = 128;
        const int frames = std::max(1, (int)((out_n + (size_t)hop - 1) / (size_t)hop));
        align::FftPlan plan((size_t)fft_n);
        std::vector<align::FftComplex> in((size_t)fft_n), fft_out((size_t)fft_n),
            scratch((size_t)fft_n);
        std::vector<double> window((size_t)fft_n);
        for (int i = 0; i < fft_n; ++i)
            window[(size_t)i] = 0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)(fft_n - 1));
        // Simple mel filterbank 20..11025 Hz.
        auto hz_to_mel = [](double hz) { return 2595.0 * std::log10(1.0 + hz / 700.0); };
        auto mel_to_hz = [](double mel) { return 700.0 * (std::pow(10.0, mel / 2595.0) - 1.0); };
        const double mel_lo = hz_to_mel(20.0), mel_hi = hz_to_mel(11025.0);
        std::vector<int> bin_lo((size_t)mel_bins), bin_hi((size_t)mel_bins);
        for (int m = 0; m < mel_bins; ++m)
        {
            const double f0 = mel_to_hz(mel_lo + (mel_hi - mel_lo) * (double)m / (double)mel_bins);
            const double f1 = mel_to_hz(mel_lo + (mel_hi - mel_lo) * (double)(m + 1) / (double)mel_bins);
            bin_lo[(size_t)m] = std::max(0, (int)std::floor(f0 * (double)fft_n / sr_out));
            bin_hi[(size_t)m] = std::min(fft_n / 2,
                std::max(bin_lo[(size_t)m] + 1,
                         (int)std::ceil(f1 * (double)fft_n / sr_out)));
        }
        std::vector<float> logmel((size_t)frames * (size_t)mel_bins, -8.0f);
        for (int f = 0; f < frames; ++f)
        {
            const int base = f * hop;
            for (int i = 0; i < fft_n; ++i)
            {
                const int idx = base + i;
                const double s = idx < (int)audio.size() ? (double)audio[(size_t)idx] : 0.0;
                in[(size_t)i] = align::FftComplex(s * window[(size_t)i], 0.0);
            }
            plan.transform(in.data(), fft_out.data(), false, scratch);
            for (int m = 0; m < mel_bins; ++m)
            {
                double e = 0.0;
                for (int b = bin_lo[(size_t)m]; b < bin_hi[(size_t)m]; ++b)
                    e += std::norm(fft_out[(size_t)b]);
                logmel[(size_t)f * (size_t)mel_bins + (size_t)m] =
                    (float)std::log(std::max(1e-8, e));
            }
        }

        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "crossfade-automix-beat");
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(1);
        opts.SetInterOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
#ifdef _WIN32
        std::wstring wpath = std::filesystem::u8path(model_path).wstring();
        Ort::Session session(env, wpath.c_str(), opts);
#else
        Ort::Session session(env, model_path.c_str(), opts);
#endif
        Ort::AllocatorWithDefaultOptions alloc;
        std::vector<std::string> in_names, out_names;
        for (size_t i = 0; i < session.GetInputCount(); ++i)
        {
            auto name = session.GetInputNameAllocated(i, alloc);
            in_names.emplace_back(name.get());
        }
        for (size_t i = 0; i < session.GetOutputCount(); ++i)
        {
            auto name = session.GetOutputNameAllocated(i, alloc);
            out_names.emplace_back(name.get());
        }
        if (in_names.empty() || out_names.empty())
        {
            res.error = "Beat model has no inputs/outputs";
            return res;
        }
        auto type_info = session.GetInputTypeInfo(0);
        auto tensor_info = type_info.GetTensorTypeAndShapeInfo();
        const auto shape = tensor_info.GetShape();
        bool channel_first = shape.size() >= 3 && shape[1] == mel_bins;
        const std::array<int64_t, 3> sh_tf = {1, (int64_t)frames, (int64_t)mel_bins};
        const std::array<int64_t, 3> sh_cf = {1, (int64_t)mel_bins, (int64_t)frames};
        std::vector<float> input_buf;
        if (channel_first)
        {
            input_buf.assign((size_t)frames * (size_t)mel_bins, 0.0f);
            for (int f = 0; f < frames; ++f)
                for (int m = 0; m < mel_bins; ++m)
                    input_buf[(size_t)m * (size_t)frames + (size_t)f] =
                        logmel[(size_t)f * (size_t)mel_bins + (size_t)m];
        }
        else
            input_buf = logmel;
        std::vector<const char *> in_ptrs, out_ptrs;
        for (const std::string &s : in_names)
            in_ptrs.push_back(s.c_str());
        for (const std::string &s : out_names)
            out_ptrs.push_back(s.c_str());
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<Ort::Value> inputs;
        inputs.push_back(Ort::Value::CreateTensor<float>(
            mem, input_buf.data(), input_buf.size(),
            (channel_first ? sh_cf : sh_tf).data(), 3));
        std::vector<Ort::Value> outputs = session.Run(
            Ort::RunOptions{nullptr}, in_ptrs.data(), inputs.data(), inputs.size(),
            out_ptrs.data(), std::min<size_t>(out_names.size(), 2));
        if (outputs.empty() || !outputs[0].IsTensor())
        {
            res.error = "Beat model returned no tensor";
            return res;
        }
        auto read_logits = [&](size_t oi, int &out_frames, int &out_classes,
                               std::vector<float> &out_vals) -> bool {
            if (oi >= outputs.size() || !outputs[oi].IsTensor())
                return false;
            auto info = outputs[oi].GetTensorTypeAndShapeInfo();
            const auto os = info.GetShape();
            const size_t total = info.GetElementCount();
            const float *data = outputs[oi].GetTensorData<float>();
            out_vals.assign(data, data + total);
            if (os.size() == 3)
            {
                out_frames = (int)os[1];
                out_classes = (int)os[2];
            }
            else if (os.size() == 2)
            {
                if ((int)os[0] == frames)
                {
                    out_frames = (int)os[0];
                    out_classes = (int)os[1];
                }
                else
                {
                    out_classes = (int)os[0];
                    out_frames = (int)os[1];
                    // transpose class-first to frame-first
                    std::vector<float> tr((size_t)out_frames * (size_t)out_classes);
                    for (int c = 0; c < out_classes; ++c)
                        for (int f = 0; f < out_frames; ++f)
                            tr[(size_t)f * (size_t)out_classes + (size_t)c] =
                                data[(size_t)c * (size_t)out_frames + (size_t)f];
                    out_vals = std::move(tr);
                }
            }
            else
            {
                out_frames = (int)total;
                out_classes = 1;
            }
            return out_frames > 0 && out_classes > 0;
        };
        int bf = 0, bc = 0;
        std::vector<float> beat_logits;
        if (!read_logits(0, bf, bc, beat_logits))
        {
            res.error = "Beat model output shape is invalid";
            return res;
        }
        const bool got_downbeat = outputs.size() >= 2 &&
                                  read_logits(1, bf, bc, beat_logits) &&
                                  outputs.size() >= 2;
        // First output is beat logits (and optionally two classes).
        int bf0 = 0, bc0 = 0;
        std::vector<float> bvals;
        read_logits(0, bf0, bc0, bvals);
        peak_pick_beats(bvals, bf0, bc0, bc0 >= 2 ? 1 : 0, 0.02, 8, res.beats);
        if (outputs.size() >= 2)
        {
            int df = 0, dc = 0;
            std::vector<float> dvals;
            if (read_logits(1, df, dc, dvals))
                peak_pick_beats(dvals, df, dc, dc >= 2 ? 1 : 0, 0.02, 20,
                                res.downbeats);
        }
        if (res.beats.empty())
        {
            res.error = "Beat model produced no beats";
            return res;
        }
        if (res.downbeats.empty())
            for (size_t i = 0; i < res.beats.size(); i += 4)
                res.downbeats.push_back(res.beats[i]);
        res.ok = true;
    }
    catch (const std::exception &e)
    {
        res.error = e.what();
    }
    return res;
}
#endif

void compute_mix_cues(MixAnalysis &a, const std::vector<float> &samples)
{
    const double dur = a.duration_sec;
    a.mix_in_sec = a.trim_start_sec;
    if (!a.downbeat_times.empty())
    {
        for (double t : a.downbeat_times)
            if (t >= a.trim_start_sec - 0.05)
            {
                a.mix_in_sec = t;
                break;
            }
    }
    else if (!a.beat_times.empty())
    {
        for (double t : a.beat_times)
            if (t >= a.trim_start_sec - 0.05)
            {
                a.mix_in_sec = t;
                break;
            }
    }
    const double max_in = a.trim_start_sec + std::max(8.0, (a.trim_end_sec - a.trim_start_sec) * 0.25);
    if (a.mix_in_sec < a.trim_start_sec || a.mix_in_sec > max_in)
        a.mix_in_sec = a.trim_start_sec;
    a.mix_in_sec = clampd(a.mix_in_sec, 0.0, std::max(0.0, dur - 0.1));

    double candidate = std::max(a.trim_start_sec + 8.0, a.trim_end_sec - 12.0);
    if (!a.energy_curve.empty())
    {
        float peak = 0.0f;
        for (float v : a.energy_curve)
            peak = std::max(peak, v);
        if (peak > 1e-5f)
        {
            const float high = peak * 0.55f;
            int last_high = -1;
            for (int i = (int)a.energy_curve.size() - 1; i >= 0; --i)
                if (a.energy_curve[(size_t)i] >= high)
                {
                    last_high = i;
                    break;
                }
            if (last_high >= 0)
                candidate = ((double)last_high + 0.5) * 0.5;
        }
    }
    const double upper = std::max(a.trim_start_sec + 1.0, a.trim_end_sec - 2.0);
    candidate = clampd(candidate, a.trim_start_sec + 1.0, upper);
    // Snap to the nearest bar/downbeat boundary around the decay start.
    if (!a.downbeat_times.empty())
    {
        double best = candidate;
        double best_d = 1e9;
        for (double t : a.downbeat_times)
        {
            if (t < a.trim_start_sec || t > upper + 15.0)
                continue;
            const double d = std::fabs(t - candidate);
            if (d < best_d)
            {
                best_d = d;
                best = t;
            }
        }
        if (best_d < 1e8)
            candidate = clampd(best, a.trim_start_sec + 0.5, upper);
    }
    else if (!a.beat_times.empty())
    {
        double best = candidate;
        double best_d = 1e9;
        for (double t : a.beat_times)
        {
            if (t < a.trim_start_sec || t > upper + 4.0)
                continue;
            const double d = std::fabs(t - candidate);
            if (d < best_d)
            {
                best_d = d;
                best = t;
            }
        }
        if (best_d < 1e8)
            candidate = clampd(best, a.trim_start_sec + 0.5, upper);
    }
    a.mix_out_sec = clampd(candidate, 0.0, std::max(0.0, dur - 0.5));
    (void)samples;
}

void try_vocal_density(MixAnalysis &a, const std::string &audio_path,
                       const std::string &audio_fp)
{
    const std::string models_dir = align::default_models_dir();
    std::vector<std::string> models;
    const align::ModelFilesStatus mfs = align::detect_model_files(models_dir);
    if (!mfs.vocal_model.empty())
        models.push_back(mfs.vocal_model);
    std::error_code ec;
    for (const auto &it : std::filesystem::directory_iterator(models_dir, ec))
    {
        if (ec)
            break;
        if (!it.is_regular_file(ec) || it.path().extension() != ".onnx")
            continue;
        std::string name = it.path().filename().string();
        for (char &c : name)
            c = (char)std::tolower((unsigned char)c);
        if (name.find("kara") != std::string::npos ||
            name.find("align") != std::string::npos ||
            name.find("mms") != std::string::npos ||
            name.find("wav2vec") != std::string::npos ||
            name.find("beat") != std::string::npos)
            continue;
        if (name.find("vocal") != std::string::npos ||
            name.find("mdx") != std::string::npos ||
            name.find("separat") != std::string::npos)
            models.push_back(it.path().string());
    }
    const std::string cache_dir = align::default_align_cache_dir();
    for (const std::string &model : models)
    {
        const std::string key = align::make_stem_cache_key(
            audio_fp, align::model_id(model), "none", align::kCacheSchemaVersion);
        const std::string path = align::vocal_stem_path(cache_dir, key);
        std::vector<float> stem, rms;
        int hop = 160;
        std::string err;
        if (!align::read_vocal_stem(path, stem, rms, hop, err) || stem.empty())
            continue;
        const double dur = (double)stem.size() / (double)align::kAlignSampleRate;
        const int seconds = std::max(1, (int)std::ceil(dur));
        a.vocal_density.assign((size_t)seconds, 0.0f);
        float peak = 0.0f;
        for (int s = 0; s < seconds; ++s)
        {
            const size_t b = (size_t)s * (size_t)align::kAlignSampleRate;
            const size_t e = std::min(stem.size(), b + (size_t)align::kAlignSampleRate);
            if (b >= e)
                continue;
            double sum = 0.0;
            for (size_t i = b; i < e; ++i)
                sum += (double)stem[i] * (double)stem[i];
            const float v = (float)std::sqrt(sum / (double)(e - b));
            a.vocal_density[(size_t)s] = v;
            peak = std::max(peak, v);
        }
        if (peak > 1e-6f)
            for (float &v : a.vocal_density)
                v = (float)clampd((double)v / (double)peak, 0.0, 1.0);
        break;
    }
    (void)audio_path;
}
} // namespace

const char *mode_name(TransitionMode mode)
{
    switch (mode)
    {
    case TransitionMode::Gapless: return "Gapless";
    case TransitionMode::SimpleCrossfade: return "SimpleCrossfade";
    case TransitionMode::TrimCrossfade: return "TrimCrossfade";
    case TransitionMode::BeatMatch: return "BeatMatch";
    }
    return "SimpleCrossfade";
}

std::string mix_cache_dir()
{
    if (const char *env = std::getenv("CROSSFADE_MIX_CACHE_DIR"))
        if (*env)
            return env;
    return p100_config_path("mix_cache");
}

std::string default_beat_model_path()
{
    if (const char *env = std::getenv("CROSSFADE_BEAT_MODEL"))
        if (*env && std::filesystem::is_regular_file(env))
            return env;
    const std::string p = align::default_models_dir() + "/beat_this.onnx";
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec) ? p : std::string();
}

std::string beat_model_id_for(const std::string &beat_model)
{
    if (beat_model.empty())
        return "builtin-dsp";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(beat_model, ec))
        return "builtin-dsp";
    return align::model_id(beat_model);
}

std::string mix_cache_key(const std::string &audio_fp, int schema_version,
                          const std::string &beat_model_id)
{
    return align::hash_hex("mix-v" + std::to_string(schema_version) + "|" + audio_fp +
                           "|" + beat_model_id);
}

std::string mix_cache_path(const std::string &audio_fp, const std::string &beat_model_id)
{
    return mix_cache_dir() + "/" +
           mix_cache_key(audio_fp, kSchemaVersion, beat_model_id) + ".json";
}

bool save_mix_analysis_json(const std::string &path, const MixAnalysis &a,
                            std::string &error)
{
    if (path.empty())
    {
        error = "Missing mix analysis output path";
        return false;
    }
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec);
    std::string json;
    json.reserve(8192);
    json += "{\"schema_version\":" + std::to_string(a.schema_version);
    json += ",\"audio_fingerprint\":\"" + json_escape(a.audio_fingerprint) + "\"";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.5f", a.duration_sec);
    json += ",\"duration_sec\":" + std::string(buf);
    std::snprintf(buf, sizeof(buf), "%.5f", a.bpm);
    json += ",\"bpm\":" + std::string(buf);
    std::snprintf(buf, sizeof(buf), "%.5f", a.bpm_confidence);
    json += ",\"bpm_confidence\":" + std::string(buf);
    json += ",\"beat_times\":";
    append_double_array(json, a.beat_times);
    json += ",\"downbeat_times\":";
    append_double_array(json, a.downbeat_times);
    json += ",\"key\":\"" + json_escape(a.key) + "\"";
    json += ",\"camelot\":\"" + json_escape(a.camelot) + "\"";
    json += ",\"key_source\":\"" + json_escape(a.key_source) + "\"";
    json += ",\"beat_source\":\"" + json_escape(a.beat_source) + "\"";
    std::snprintf(buf, sizeof(buf), "%.4f", a.trim_start_sec);
    json += ",\"trim_start_sec\":" + std::string(buf);
    std::snprintf(buf, sizeof(buf), "%.4f", a.trim_end_sec);
    json += ",\"trim_end_sec\":" + std::string(buf);
    json += ",\"energy_curve\":";
    append_float_array(json, a.energy_curve);
    json += ",\"vocal_density\":";
    append_float_array(json, a.vocal_density);
    std::snprintf(buf, sizeof(buf), "%.4f", a.mix_out_sec);
    json += ",\"mix_out_sec\":" + std::string(buf);
    std::snprintf(buf, sizeof(buf), "%.4f", a.mix_in_sec);
    json += ",\"mix_in_sec\":" + std::string(buf);
    json += "}";
    if (!atomic_file::replace_text(path, json))
    {
        error = "Could not write mix analysis: " + path;
        return false;
    }
    return true;
}

bool parse_mix_analysis_json(const std::string &json, MixAnalysis &out,
                             std::string &error)
{
    out = MixAnalysis{};
    jsonv::Value root;
    std::string perr;
    if (!jsonv::Value::parse(json, root, perr) || !root.is_object())
    {
        error = "Invalid mix analysis JSON: " + perr;
        return false;
    }
    out.schema_version = (int)root.get("schema_version").as_int(0);
    out.audio_fingerprint = root.str("audio_fingerprint");
    out.duration_sec = root.get("duration_sec").as_double(0.0);
    out.bpm = root.get("bpm").as_double(0.0);
    out.bpm_confidence = root.get("bpm_confidence").as_double(0.0);
    read_double_array(root, "beat_times", out.beat_times);
    read_double_array(root, "downbeat_times", out.downbeat_times);
    out.key = root.str("key");
    out.camelot = root.str("camelot");
    out.key_source = root.str("key_source");
    out.beat_source = root.str("beat_source");
    out.trim_start_sec = root.get("trim_start_sec").as_double(0.0);
    out.trim_end_sec = root.get("trim_end_sec").as_double(out.duration_sec);
    read_float_array(root, "energy_curve", out.energy_curve);
    read_float_array(root, "vocal_density", out.vocal_density);
    out.mix_out_sec = root.get("mix_out_sec").as_double(0.0);
    out.mix_in_sec = root.get("mix_in_sec").as_double(0.0);
    if (out.schema_version <= 0 || out.duration_sec <= 0.0)
    {
        error = "Mix analysis JSON is missing required fields";
        return false;
    }
    return true;
}

bool load_cached_mix_analysis(const std::string &audio_path,
                              const std::string &beat_model_path, MixAnalysis &out)
{
    if (audio_path.empty())
        return false;
    const std::string fp = align::audio_fingerprint(audio_path);
    const std::string path =
        mix_cache_path(fp, beat_model_id_for(beat_model_path));
    const std::string text = read_all(path);
    if (text.empty())
        return false;
    std::string err;
    if (!parse_mix_analysis_json(text, out, err))
        return false;
    if (out.schema_version != kSchemaVersion || out.audio_fingerprint != fp)
        return false;
    return true;
}

bool mix_cache_contains(const std::string &audio_path,
                        const std::string &beat_model_path)
{
    if (audio_path.empty())
        return false;
    const std::string fp = align::audio_fingerprint(audio_path);
    const std::string path = mix_cache_path(fp, beat_model_id_for(beat_model_path));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
        return false;
    MixAnalysis cached;
    std::string parse_error;
    return parse_mix_analysis_json(read_all(path), cached, parse_error) &&
           cached.schema_version == kSchemaVersion &&
           cached.audio_fingerprint == fp && cached.duration_sec > 0.0;
}

CacheStats mix_cache_stats()
{
    CacheStats st;
    std::error_code ec;
    const auto dir = std::filesystem::path(mix_cache_dir());
    if (!std::filesystem::is_directory(dir, ec))
        return st;
    for (const auto &it : std::filesystem::directory_iterator(dir, ec))
    {
        if (ec)
            break;
        if (!it.is_regular_file(ec) || it.path().extension() != ".json")
            continue;
        const std::string name = it.path().filename().string();
        if (name == "negative_cache.json")
            continue;
        ++st.count;
        st.bytes += (uint64_t)it.file_size(ec);
    }
    return st;
}

void clear_mix_cache()
{
    std::error_code ec;
    std::filesystem::remove_all(mix_cache_dir(), ec);
}

bool analyze_audio(const AnalyzeOptions &options, MixAnalysis &out,
                   const AnalyzeProgress &progress, std::string &error)
{
    error.clear();
    out = MixAnalysis{};
    if (options.audio_path.empty())
    {
        error = "Missing --audio path";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(options.audio_path, ec))
    {
        error = "Audio file not found: " + options.audio_path;
        return false;
    }
    const std::string fp = align::audio_fingerprint(options.audio_path);
    const std::string beat_model = options.beat_model.empty()
                                       ? default_beat_model_path()
                                       : options.beat_model;
    const std::string beat_id = beat_model_id_for(beat_model);
    const std::string cache_path =
        mix_cache_path(fp, beat_id);
    if (!options.force)
    {
        const std::string text = read_all(cache_path);
        if (!text.empty())
        {
            MixAnalysis cached;
            std::string perr;
            if (parse_mix_analysis_json(text, cached, perr) &&
                cached.schema_version == kSchemaVersion &&
                cached.audio_fingerprint == fp)
            {
                out = cached;
                if (!options.out_path.empty())
                {
                    std::string werr;
                    if (!save_mix_analysis_json(options.out_path, out, werr))
                    {
                        error = werr;
                        return false;
                    }
                }
                if (progress)
                    progress("Cached", 100);
                return true;
            }
        }
    }
    if (progress)
        progress("Decoding audio", 10);
    std::vector<float> samples;
    if (!align::decode_mono_16k(options.audio_path, samples, error))
        return false;
    if (samples.empty())
    {
        error = "Decoded audio is empty";
        return false;
    }
    const double dur = (double)samples.size() / (double)kSampleRate;
    if (dur > kMaxAnalysisSeconds)
    {
        error = "Audio is longer than the 15-minute AutoMix analysis cap";
        return false;
    }
    out.schema_version = kSchemaVersion;
    out.audio_fingerprint = fp;
    out.duration_sec = dur;

    if (progress)
        progress("Analyzing energy", 25);
    // 50 ms RMS envelope.
    const int hop50 = kSampleRate / 20;
    std::vector<float> rms;
    align::compute_rms_envelope(samples, hop50, rms);
    float peak_rms = 0.0f;
    for (float v : rms)
        peak_rms = std::max(peak_rms, v);
    int first_active = -1, last_active = -1;
    const float noise_threshold = std::max(0.0012f, peak_rms * 0.03f);
    if (peak_rms > 1e-5f)
    {
        for (int i = 0; i < (int)rms.size(); ++i)
            if (rms[(size_t)i] >= noise_threshold)
            {
                first_active = i;
                break;
            }
        for (int i = (int)rms.size() - 1; i >= 0; --i)
            if (rms[(size_t)i] >= noise_threshold)
            {
                last_active = i;
                break;
            }
    }
    if (first_active >= 0 && last_active >= first_active)
    {
        out.trim_start_sec = clampd((double)first_active * 0.05 - 0.08, 0.0, dur);
        out.trim_end_sec =
            clampd(((double)last_active + 1.0) * 0.05 + 0.12, 0.0, dur);
        if (out.trim_end_sec - out.trim_start_sec < 1.0)
        {
            out.trim_start_sec = 0.0;
            out.trim_end_sec = dur;
        }
    }
    else
    {
        out.trim_start_sec = 0.0;
        out.trim_end_sec = dur;
    }
    // Coarse 0.5 s energy curve normalized 0..1.
    const int bins = std::max(1, (int)std::ceil(dur / 0.5));
    out.energy_curve.assign((size_t)bins, 0.0f);
    float max_energy = 0.0f;
    for (int b = 0; b < bins; ++b)
    {
        const size_t s0 = (size_t)((double)b * 0.5 * kSampleRate);
        const size_t s1 = std::min(samples.size(), (size_t)((double)(b + 1) * 0.5 * kSampleRate));
        if (s0 >= s1)
            continue;
        double sum = 0.0;
        for (size_t i = s0; i < s1; ++i)
            sum += (double)samples[i] * (double)samples[i];
        const float v = (float)std::sqrt(sum / (double)(s1 - s0));
        out.energy_curve[(size_t)b] = v;
        max_energy = std::max(max_energy, v);
    }
    if (max_energy > 1e-6f)
        for (float &v : out.energy_curve)
            v = (float)clampd((double)v / (double)max_energy, 0.0, 1.0);

    if (progress)
        progress("Estimating key", 45);
    KeyResult key = estimate_key(samples, out.trim_start_sec, out.trim_end_sec);
    out.key = key.key;
    out.camelot = key.camelot;
    out.key_source = "builtin-chroma";

    if (progress)
        progress("Tracking tempo and beats", 60);
    TempoResult tempo = estimate_tempo(samples, out.trim_start_sec, out.trim_end_sec, dur);
    out.bpm = tempo.bpm;
    out.bpm_confidence = tempo.confidence;
    out.beat_times = std::move(tempo.beats);
    out.downbeat_times = std::move(tempo.downbeats);
    out.beat_source = "builtin-dsp";
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
    if (!beat_model.empty() && std::filesystem::is_regular_file(beat_model, ec))
    {
        if (progress)
            progress("Beat This! ONNX", 75);
        BeatOnnxResult br = run_beat_this_onnx(beat_model, samples);
        if (br.ok && !br.beats.empty())
        {
            out.beat_times = std::move(br.beats);
            out.downbeat_times = std::move(br.downbeats);
            out.beat_source = "beat-this-onnx";
            if (out.bpm_confidence < 0.55)
                out.bpm_confidence = 0.55;
            if (out.bpm <= 0.0 && out.beat_times.size() >= 2)
            {
                double sum = 0.0;
                for (size_t i = 1; i < out.beat_times.size(); ++i)
                    sum += out.beat_times[i] - out.beat_times[i - 1];
                const double avg = sum / (double)(out.beat_times.size() - 1);
                if (avg > 0.05)
                {
                    double bpm = 60.0 / avg;
                    while (bpm < 60.0)
                        bpm *= 2.0;
                    while (bpm > 190.0)
                        bpm /= 2.0;
                    out.bpm = bpm;
                }
            }
        }
        else
        {
            std::fprintf(stderr, "[crossfade-align] Beat This! model fallback: %s\n",
                         br.error.c_str());
        }
    }
#else
    (void)beat_model;
#endif

    if (progress)
        progress("Cue points", 88);
    try_vocal_density(out, options.audio_path, fp);
    compute_mix_cues(out, samples);

    if (!save_mix_analysis_json(cache_path, out, error))
        return false;
    if (!options.out_path.empty() &&
        options.out_path != cache_path &&
        !save_mix_analysis_json(options.out_path, out, error))
        return false;
    if (progress)
        progress("Done", 100);
    return true;
}

// ---------------------------------------------------------------------------
// Transition planner (pure)
// ---------------------------------------------------------------------------
TempoMatch choose_tempo_ratio(double out_bpm, double in_bpm, int max_shift_pct)
{
    TempoMatch m;
    if (out_bpm <= 0.0 || in_bpm <= 0.0)
        return m;
    struct Cand
    {
        double out_ref;
        int mult;
    };
    const Cand cands[3] = {{out_bpm, 1}, {out_bpm * 2.0, 2}, {out_bpm * 0.5, 0}};
    double best_dist = 1e9;
    for (const Cand &c : cands)
    {
        const double ratio = c.out_ref / in_bpm;
        const double dist = std::fabs(ratio - 1.0);
        if (dist < best_dist)
        {
            best_dist = dist;
            m.ratio = ratio;
            m.out_multiple = c.mult;
        }
    }
    m.within_threshold =
        std::fabs(m.ratio - 1.0) <= (double)std::max(0, max_shift_pct) / 100.0 + 1e-9;
    return m;
}

double camelot_compatibility(const std::string &a, const std::string &b)
{
    auto parse = [](const std::string &s, int &num, char &letter) -> bool {
        if (s.size() < 2)
            return false;
        letter = (char)std::toupper((unsigned char)s.back());
        if (letter != 'A' && letter != 'B')
            return false;
        int v = 0;
        for (size_t i = 0; i + 1 < s.size(); ++i)
        {
            if (!std::isdigit((unsigned char)s[i]))
                return false;
            v = v * 10 + (s[i] - '0');
        }
        if (v < 1 || v > 12)
            return false;
        num = v;
        return true;
    };
    int na = 0, nb = 0;
    char la = 0, lb = 0;
    if (!parse(a, na, la) || !parse(b, nb, lb))
        return 0.4;
    if (na == nb && la == lb)
        return 1.0;
    if (na == nb)
        return 0.85; // relative major/minor
    int diff = std::abs(na - nb);
    diff = std::min(diff, 12 - diff);
    if (diff == 1)
        return 0.78;
    if (diff == 2)
        return 0.55;
    return 0.20;
}

double speed_at_progress(double target_ratio, double user_speed, double progress,
                         double ramp_start)
{
    const double p = clampd(progress, 0.0, 1.0);
    ramp_start = clampd(ramp_start, 0.0, 0.95);
    const double start = user_speed * target_ratio;
    if (p <= ramp_start)
        return start;
    if (p >= 1.0)
        return user_speed;
    const double u = (p - ramp_start) / (1.0 - ramp_start);
    const double e = u * u * (3.0 - 2.0 * u);
    return start + (user_speed - start) * e;
}

RuntimeMixState runtime_state_at(const TransitionPlan &plan, double progress,
                                 double user_speed)
{
    RuntimeMixState st;
    st.incoming_speed = speed_at_progress(plan.target_speed_ratio, user_speed, progress);
    if (plan.use_bass_swap)
    {
        const double p = clampd(progress, 0.0, 1.0);
        const double out_cut = clampd((p - 0.35) / 0.15, 0.0, 1.0);
        const double in_open = clampd((p - 0.50) / 0.15, 0.0, 1.0);
        st.outgoing_low_db = -12.0 * out_cut;
        st.incoming_low_db = -12.0 * (1.0 - in_open);
        st.bass_swap = true;
    }
    return st;
}

RuntimeMixState reset_runtime_state(double user_speed)
{
    RuntimeMixState st;
    st.incoming_speed = user_speed;
    st.outgoing_low_db = 0.0;
    st.incoming_low_db = 0.0;
    st.bass_swap = false;
    return st;
}

namespace
{
TransitionPlan make_gapless(double out_dur, const char *reason)
{
    TransitionPlan p;
    p.mode = TransitionMode::Gapless;
    p.out_start_sec = std::max(0.0, out_dur);
    p.in_start_sec = 0.0;
    p.duration_sec = 0.0;
    p.target_speed_ratio = 1.0;
    p.bar_count = 0;
    p.use_bass_swap = false;
    p.compatibility_score = 0.0;
    p.reason = reason;
    return p;
}

std::mutex g_last_decision_mutex;
std::string g_last_decision_line;

TransitionPlan make_simple(const PlannerInput &in, const char *reason)
{
    double out_dur = in.out_duration_sec;
    if (out_dur <= 0.0 && in.out)
        out_dur = in.out->duration_sec;
    // Smart AutoMix never silently hard-cuts on missing/pending/stale/error
    // analysis: if the plain crossfade is disabled or 0 s, use a 4 s fallback.
    double dur = in.fallback_crossfade_sec > 0.05
                     ? in.fallback_crossfade_sec
                     : kFallbackCrossfadeSec;
    if (out_dur > 0.0)
        dur = std::min(dur, out_dur * 0.5);
    if (dur <= 0.05)
        dur = kFallbackCrossfadeSec;
    TransitionPlan p;
    p.mode = TransitionMode::SimpleCrossfade;
    p.duration_sec = dur;
    p.out_start_sec = std::max(0.0, out_dur - dur);
    p.in_start_sec = 0.0;
    p.target_speed_ratio = 1.0;
    p.compatibility_score = 0.0;
    p.reason = reason;
    return p;
}

TransitionPlan make_trim(const PlannerInput &in, const char *reason)
{
    const MixAnalysis *o = in.out;
    const MixAnalysis *i = in.in;
    double out_dur = in.out_duration_sec > 0.0
                         ? in.out_duration_sec
                         : (o ? o->duration_sec : 0.0);
    double in_dur = in.in_duration_sec > 0.0
                        ? in.in_duration_sec
                        : (i ? i->duration_sec : 0.0);
    if (!o || !i || out_dur <= 0.0 || in_dur <= 0.0)
        return make_simple(in, reason);
    const double out_trim = in.trim_silence
                                ? clampd(o->trim_end_sec > 0.0 ? o->trim_end_sec : out_dur,
                                         0.0, out_dur)
                                : out_dur;
    const double in_trim = in.trim_silence
                               ? clampd(i->trim_start_sec, 0.0, std::max(0.0, in_dur - 0.2))
                               : 0.0;
    double dur = 2.4;
    if (in.transition_length == 1)
        dur = 1.5;
    else if (in.transition_length == 2)
        dur = 2.2;
    else if (in.transition_length == 3)
        dur = 3.0;
    if (out_dur > 0.0)
        dur = std::min(dur, out_dur * 0.5);
    dur = clampd(dur, 1.5, 3.0);
    if (out_dur <= dur)
        return make_simple(in, reason);
    TransitionPlan p;
    p.mode = TransitionMode::TrimCrossfade;
    p.duration_sec = dur;
    p.out_start_sec = std::max(0.0, std::min(out_trim, out_dur - dur));
    p.out_start_sec = std::max(0.0, out_dur - dur < p.out_start_sec
                                        ? out_dur - dur
                                        : p.out_start_sec);
    p.in_start_sec = in_trim;
    p.target_speed_ratio = 1.0;
    p.bar_count = 0;
    p.use_bass_swap = false;
    p.compatibility_score = 0.0;
    p.reason = reason;
    return p;
}

double snap_to_incoming_grid(const MixAnalysis &in, double t, double limit)
{
    double best = t;
    double best_d = 1e9;
    const auto &grid = !in.downbeat_times.empty() ? in.downbeat_times : in.beat_times;
    for (double b : grid)
    {
        if (b < 0.0 || b >= limit - 0.05)
            continue;
        const double d = std::fabs(b - t);
        if (d < best_d)
        {
            best_d = d;
            best = b;
        }
    }
    if (best_d > 1e8)
        return clampd(t, 0.0, std::max(0.0, limit - 0.05));
    return clampd(best, 0.0, std::max(0.0, limit - 0.05));
}
} // namespace

TransitionPlan plan_transition(const PlannerInput &in)
{
    double out_dur = in.out_duration_sec;
    double in_dur = in.in_duration_sec;
    if (out_dur <= 0.0 && in.out)
        out_dur = in.out->duration_sec;
    if (in_dur <= 0.0 && in.in)
        in_dur = in.in->duration_sec;

    if (in.respect_album_order && in.same_album_consecutive)
        return make_gapless(out_dur, "same-album consecutive track");
    if (in.exclusive_audio)
        return make_gapless(out_dur, "exclusive audio output");
    if (in.podcast || in.long_mix)
        return make_simple(in, "podcast/spoken/long mix fallback");
    if (in.low_power)
        return make_simple(in, "low power: AutoMix disabled");
    if (!in.out || !in.in)
        return make_simple(in, "missing mix analysis");
    const MixAnalysis &o = *in.out;
    const MixAnalysis &i = *in.in;
    if (o.duration_sec <= 0.0 || i.duration_sec <= 0.0)
        return make_simple(in, "invalid mix analysis");

    if (o.bpm <= 0.0 || i.bpm <= 0.0 ||
        o.bpm_confidence < kHighBeatConfidence ||
        i.bpm_confidence < kHighBeatConfidence)
        return make_simple(in, "low beat confidence");

    if (in.fullscreen_video || std::fabs(in.playback_speed - 1.0) > 1e-4)
        return make_trim(in, "video/custom speed: no tempo shift");

    const TempoMatch match = choose_tempo_ratio(o.bpm, i.bpm, in.max_tempo_shift_pct);
    if (!match.within_threshold)
        return make_trim(in, "tempo gap exceeds threshold");

    const double key_score = camelot_compatibility(o.camelot, i.camelot);
    double bars = 8;
    if (in.transition_length == 1)
        bars = 4;
    else if (in.transition_length == 2)
        bars = 8;
    else if (in.transition_length == 3)
        bars = 16;
    else
    {
        if (key_score >= 0.75)
            bars = 8;
        else if (key_score >= 0.5)
            bars = 4;
        else
            bars = 2;
    }
    if (key_score < 0.45)
        bars = std::min(bars, 4.0); // clashing keys: shorten to 2-4 bars
    else if (key_score >= 0.85 && in.transition_length == 0)
        bars = 8;

    double duration = bars * 4.0 * (60.0 / o.bpm);
    if (duration > 24.0)
    {
        duration = 24.0;
        bars = std::max(1.0, std::round(duration / (4.0 * 60.0 / o.bpm)));
    }
    if (duration < 2.0)
    {
        duration = 2.0;
        bars = 1.0;
    }
    if (out_dur > 0.0 && duration > out_dur * 0.75)
    {
        duration = std::max(2.0, out_dur * 0.5);
        bars = std::max(1.0, std::round(duration / (4.0 * 60.0 / o.bpm)));
    }
    TransitionPlan p;
    p.mode = TransitionMode::BeatMatch;
    p.bar_count = (int)bars;
    p.duration_sec = duration;
    double out_start = o.mix_out_sec;
    if (out_start <= 0.0)
        out_start = std::max(0.0, out_dur - duration);
    out_start = clampd(out_start, 0.0, std::max(0.0, out_dur - duration));
    p.out_start_sec = out_start;
    p.in_start_sec = snap_to_incoming_grid(i, std::max(0.0, i.mix_in_sec), in_dur);
    p.target_speed_ratio = match.ratio;
    p.use_bass_swap = in.bass_swap_enabled && in.bass_swap_supported;
    p.compatibility_score = clampd(0.55 * key_score +
                                       0.45 * std::min(o.bpm_confidence, i.bpm_confidence),
                                   0.0, 1.0);
    p.reason = "beat match";
    return p;
}

void set_last_decision_line(const std::string &line)
{
    std::lock_guard<std::mutex> lock(g_last_decision_mutex);
    g_last_decision_line = line;
}

std::string last_decision_line()
{
    std::lock_guard<std::mutex> lock(g_last_decision_mutex);
    return g_last_decision_line;
}

} // namespace automix
