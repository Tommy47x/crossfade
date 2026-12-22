#include "playback/automix.h"

#include "align/align_audio.h"
#include "align/align_cache.h"
#include "align/align_fft.h"
#include "align/align_onnx.h"
#include "align/align_profile.h"
#include "json_value.h"
#include "paths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <deque>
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
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dml_provider_factory.h>
#include <windows.h>
#endif
#include "atomic_file.h"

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
    const int fft_n = 2048;
    const int hop = 1024;
    const int bins = fft_n / 2 + 1;
    const size_t frames = (end - start) / (size_t)hop;
    align::FftPlan plan((size_t)fft_n);
    std::vector<align::FftComplex> in((size_t)fft_n), fft_out((size_t)fft_n),
        scratch((size_t)fft_n);
    std::vector<double> window((size_t)fft_n);
    for (int i = 0; i < fft_n; ++i)
        window[(size_t)i] = 0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)(fft_n - 1));
    // Magnitude matrix for harmonic/percussive separation. Temporal median
    // keeps sustained harmonic partials; subtraction of the per-frame
    // spectral median rejects broadband drum/transient energy.
    std::vector<float> mags(frames * (size_t)bins, 0.0f);
    for (size_t fi = 0; fi < frames; ++fi)
    {
        const size_t base = start + fi * (size_t)hop;
        if (base + (size_t)fft_n > n)
            break;
        for (int i = 0; i < fft_n; ++i)
            in[(size_t)i] = align::FftComplex(
                (double)samples[base + (size_t)i] * window[(size_t)i], 0.0);
        plan.transform(in.data(), fft_out.data(), false, scratch);
        for (int b = 0; b < bins; ++b)
            mags[fi * (size_t)bins + (size_t)b] = (float)std::abs(fft_out[(size_t)b]);
    }
    std::array<double, 12> chroma{};
    std::vector<float> frame_vals;
    frame_vals.reserve(5);
    for (size_t fi = 0; fi < frames; ++fi)
    {
        if (fi * (size_t)hop + start + (size_t)fft_n > n)
            break;
        // Estimate broadband percussive floor from a sparse sample of bins.
        std::vector<float> sample_bins;
        sample_bins.reserve((size_t)bins / 4);
        for (int b = 2; b < bins; b += 4)
            sample_bins.push_back(mags[fi * (size_t)bins + (size_t)b]);
        std::nth_element(sample_bins.begin(),
                         sample_bins.begin() + sample_bins.size() / 2,
                         sample_bins.end());
        const float perc_floor =
            sample_bins.empty() ? 0.0f : sample_bins[sample_bins.size() / 2];
        for (int b = 2; b < bins; ++b)
        {
            frame_vals.clear();
            for (int k = -2; k <= 2; ++k)
            {
                const long j = (long)fi + k;
                const long jj = std::max(0L, std::min((long)frames - 1, j));
                frame_vals.push_back(mags[(size_t)jj * (size_t)bins + (size_t)b]);
            }
            std::nth_element(frame_vals.begin(), frame_vals.begin() + 2,
                             frame_vals.end());
            const double harmonic =
                std::max(0.0, (double)frame_vals[2] - 1.6 * (double)perc_floor);
            if (harmonic <= 1e-9)
                continue;
            const double freq = (double)b * (double)kSampleRate / (double)fft_n;
            if (freq < 65.0 || freq > 1300.0)
                continue;
            const double midi = 69.0 + 12.0 * std::log2(freq / 440.0);
            const int note = (int)std::lround(midi);
            int pc = note % 12;
            if (pc < 0)
                pc += 12;
            // C2..C6 weighting: emphasize the mid octaves where harmony is
            // clearest while keeping bass roots and upper partials present.
            const double oct = (double)note / 12.0;
            const double weight = 1.0 / (1.0 + 0.35 * std::fabs(oct - 4.3));
            chroma[(size_t)pc] += harmonic * harmonic * weight;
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
    double bpm = 0.0;
    double confidence = 0.0;
    std::string provider;
    std::string error;
};

float slaney_hz_to_mel(float hz)
{
    const double f_min = 0.0;
    const double f_sp = 200.0 / 3.0;
    double mels = ((double)hz - f_min) / f_sp;
    const double min_log_hz = 1000.0;
    const double min_log_mel = (min_log_hz - f_min) / f_sp;
    const double logstep = std::log(6.4) / 27.0;
    if (hz >= min_log_hz)
        mels = min_log_mel + std::log((double)hz / min_log_hz) / logstep;
    return (float)mels;
}

double slaney_mel_to_hz(double mel)
{
    const double f_min = 0.0;
    const double f_sp = 200.0 / 3.0;
    double freqs = f_min + f_sp * mel;
    const double min_log_hz = 1000.0;
    const double min_log_mel = (min_log_hz - f_min) / f_sp;
    const double logstep = std::log(6.4) / 27.0;
    if (mel >= min_log_mel)
        freqs = min_log_hz * std::exp(logstep * (mel - min_log_mel));
    return freqs;
}

// Beat This! uses 22.05 kHz mono, n_fft=1024, hop=441 (50 fps), Slaney 128
// mel bands 30..11000 Hz, amplitude spectrum / sqrt(win), log1p(1000*x).
std::vector<float> beat_mel_spectrogram(const std::vector<float> &audio)
{
    constexpr int sr = 22050;
    constexpr int n_fft = 1024;
    constexpr int hop = 441;
    constexpr int n_mels = 128;
    constexpr double amin = 1e-10;
    constexpr double log_mul = 1000.0;
    const double mel_min = slaney_hz_to_mel(30.0f);
    const double mel_max = slaney_hz_to_mel(11000.0f);
    std::vector<double> hz_points((size_t)n_mels + 2);
    for (int i = 0; i < n_mels + 2; ++i)
        hz_points[(size_t)i] =
            slaney_mel_to_hz(mel_min + (mel_max - mel_min) * (double)i / (double)(n_mels + 1));
    // Sparse triangular filterbank: each FFT bin touches only a few mel
    // bands, so store non-zero weights per bin instead of scanning all 128
    // bands per bin (about 15x fewer multiply-adds per frame).
    std::vector<std::vector<std::pair<int, double>>> filter(
        (size_t)(n_fft / 2 + 1));
    for (int k = 0; k <= n_fft / 2; ++k)
    {
        const double hz = (double)k * (double)sr / (double)n_fft;
        for (int m = 0; m < n_mels; ++m)
        {
            const double left = hz_points[(size_t)m];
            const double center = hz_points[(size_t)m + 1];
            const double right = hz_points[(size_t)m + 2];
            const double up = center > left ? (hz - left) / (center - left) : 0.0;
            const double down = right > center ? (right - hz) / (right - center) : 0.0;
            const double w = std::max(0.0, std::min(up, down));
            if (w > 0.0)
                filter[(size_t)k].emplace_back(m, w);
        }
    }
    const int pad = n_fft / 2;
    const int n_in = (int)audio.size();
    if (n_in <= 0)
        return {};
    std::vector<float> padded;
    padded.reserve((size_t)n_in + (size_t)(2 * pad));
    for (int i = pad; i >= 1; --i)
    {
        const int idx = std::min(n_in - 1, i);
        padded.push_back(audio[(size_t)idx]);
    }
    padded.insert(padded.end(), audio.begin(), audio.end());
    for (int i = 1; i <= pad; ++i)
    {
        const int idx = std::max(0, n_in - 1 - i);
        padded.push_back(audio[(size_t)idx]);
    }
    const int num_frames = ((int)padded.size() - n_fft) / hop + 1;
    if (num_frames <= 0)
        return {};
    std::vector<float> window((size_t)n_fft);
    for (int i = 0; i < n_fft; ++i)
        window[(size_t)i] =
            (float)(0.5 * (1.0 - std::cos(2.0 * kPi * (double)i / (double)n_fft)));
    align::FftPlan plan((size_t)n_fft);
    std::vector<align::FftComplex> in((size_t)n_fft), out((size_t)n_fft),
        scratch((size_t)n_fft);
    std::vector<double> amp((size_t)(n_fft / 2 + 1));
    std::vector<float> result((size_t)num_frames * (size_t)n_mels, 0.0f);
    const double norm = std::sqrt((double)n_fft);
    for (int f = 0; f < num_frames; ++f)
    {
        const int base = f * hop;
        for (int i = 0; i < n_fft; ++i)
            in[(size_t)i] = align::FftComplex(
                (double)padded[(size_t)(base + i)] * window[(size_t)i], 0.0);
        plan.transform(in.data(), out.data(), false, scratch);
        for (int k = 0; k <= n_fft / 2; ++k)
            amp[(size_t)k] = std::abs(out[(size_t)k]) / norm;
        std::array<double, n_mels> mel{};
        for (int k = 0; k <= n_fft / 2; ++k)
        {
            const double a = amp[(size_t)k];
            if (a <= 0.0)
                continue;
            for (const auto &entry : filter[(size_t)k])
                mel[(size_t)entry.first] += a * entry.second;
        }
        for (int m = 0; m < n_mels; ++m)
            result[(size_t)f * (size_t)n_mels + (size_t)m] =
                (float)std::log1p(log_mul * std::max(mel[(size_t)m], amin));
    }
    return result;
}

void postprocess_beat_logits(const std::vector<float> &beat_logits,
                             const std::vector<float> &downbeat_logits, int nframes,
                             double fps, std::vector<double> &beats,
                             std::vector<double> &downbeats)
{
    auto pick = [&](const std::vector<float> &logits) {
        std::vector<int> peaks;
        if ((int)logits.size() < nframes)
            return peaks;
        for (int i = 0; i < nframes; ++i)
        {
            const float v = logits[(size_t)i];
            if (v <= 0.0f)
                continue;
            bool is_max = true;
            for (int k = -3; k <= 3; ++k)
            {
                const int j = i + k;
                if (j < 0 || j >= nframes)
                    continue;
                if (logits[(size_t)j] > v)
                {
                    is_max = false;
                    break;
                }
            }
            if (!is_max)
                continue;
            if (!peaks.empty() && i - peaks.back() <= 1)
                continue;
            peaks.push_back(i);
        }
        return peaks;
    };
    std::vector<int> bf = pick(beat_logits);
    std::vector<int> df = pick(downbeat_logits);
    // Deduplicate within width 1 using the reference mean-cluster rule.
    auto dedupe = [](std::vector<int> p) {
        std::vector<int> out;
        if (p.empty())
            return out;
        double cur = p[0];
        int c = 1;
        for (size_t i = 1; i < p.size(); ++i)
        {
            if ((double)p[i] - cur <= 1.0)
            {
                ++c;
                cur += ((double)p[i] - cur) / c;
            }
            else
            {
                out.push_back((int)std::lround(cur));
                cur = p[i];
                c = 1;
            }
        }
        out.push_back((int)std::lround(cur));
        return out;
    };
    bf = dedupe(bf);
    df = dedupe(df);
    for (int f : bf)
        beats.push_back((double)f / fps);
    std::vector<double> down;
    for (int f : df)
        down.push_back((double)f / fps);
    // Move each downbeat to the nearest beat and deduplicate.
    if (!beats.empty())
    {
        for (double &d : down)
        {
            double best = d, best_diff = 1e9;
            for (double b : beats)
            {
                const double diff = std::fabs(b - d);
                if (diff < best_diff)
                {
                    best_diff = diff;
                    best = b;
                }
            }
            d = best;
        }
        std::sort(down.begin(), down.end());
        down.erase(std::unique(down.begin(), down.end()), down.end());
    }
    downbeats = std::move(down);
}

BeatOnnxResult run_beat_this_onnx(const std::string &model_path,
                                  const std::vector<float> &samples_16k,
                                  const AnalyzeOptions &options)
{
    BeatOnnxResult res;
    if (model_path.empty())
    {
        res.error = "No beat model path";
        return res;
    }
    try
    {
        std::string ep = options.ep;
        for (char &c : ep)
            c = (char)std::tolower((unsigned char)c);
        const bool want_dml = ep.empty() || ep == "auto" || ep == "dml";
        const bool strict = options.require_gpu || align::require_gpu();
        if (strict && !want_dml)
        {
            res.error = "--require-gpu rejects --ep " + ep;
            return res;
        }
        const double sr_in = (double)kSampleRate;
        const double sr_out = 22050.0;
        const size_t out_n =
            (size_t)std::llround((double)samples_16k.size() * sr_out / sr_in);
        std::vector<float> audio(out_n, 0.0f);
        const double step = sr_in / sr_out;
        for (size_t i = 0; i < out_n; ++i)
        {
            const double src = (double)i * step;
            const size_t i0 = (size_t)src;
            const double fr = src - (double)i0;
            if (i0 + 1 < samples_16k.size())
                audio[i] = (float)((1.0 - fr) * samples_16k[i0] +
                                   fr * samples_16k[i0 + 1]);
            else if (i0 < samples_16k.size())
                audio[i] = samples_16k[i0];
        }
        int nframes = (int)(audio.size() / 441) + 1;
        const int n_mels = 128;
        std::vector<float> logmel = beat_mel_spectrogram(audio);
        if ((int)(logmel.size() / (size_t)n_mels) != nframes)
            nframes = (int)(logmel.size() / (size_t)n_mels);
        if (nframes <= 0)
        {
            res.error = "Beat spectrogram is empty";
            return res;
        }
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "crossfade-automix-beat");
        Ort::SessionOptions opts;
        const int threads = options.threads > 0 ? options.threads : align::default_align_threads();
        opts.SetIntraOpNumThreads(std::min(threads, 8));
        opts.SetInterOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        bool used_dml = false;
#if defined(CROSSFADE_USE_DML) && defined(_WIN32)
        if (want_dml)
        {
            opts.DisableMemPattern();
            opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            OrtStatus *st = OrtSessionOptionsAppendExecutionProvider_DML(
                opts, std::max(0, options.device_id));
            if (st)
            {
                const char *msg = Ort::GetApi().GetErrorMessage(st);
                res.error = msg ? msg : "DirectML execution provider unavailable";
                Ort::GetApi().ReleaseStatus(st);
                if (strict)
                    return res;
                res.error.clear();
                std::fprintf(stderr, "[AutoMix] Beat This! DirectML unavailable (%s); "
                                     "falling back to CPU\n",
                             msg ? msg : "unknown");
            }
            else
            {
                used_dml = true;
                // Beat This! is exported with a dynamic time axis named "time".
                try
                {
                    opts.AddFreeDimensionOverrideByName("time", 1500);
                }
                catch (const std::exception &e)
                {
                    std::fprintf(stderr, "[AutoMix] Beat This! fixed-shape override: %s\n",
                                 e.what());
                }
            }
        }
#else
        if (want_dml && strict)
        {
            res.error = "DirectML is not compiled in this build (--require-gpu)";
            return res;
        }
#endif
        if (want_dml && strict && !used_dml)
        {
            if (res.error.empty())
                res.error = "Beat This! GPU session unavailable (--require-gpu)";
            return res;
        }
        if (want_dml && !used_dml)
            std::fprintf(stderr, "[AutoMix] Beat This! using CPU execution provider\n");
        const auto st0 = std::chrono::steady_clock::now();
#ifdef _WIN32
        const std::wstring wpath = std::filesystem::u8path(model_path).wstring();
        Ort::Session session(env, wpath.c_str(), opts);
#else
        Ort::Session session(env, model_path.c_str(), opts);
#endif
        const double load_sec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - st0).count();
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
        if (in_names.empty() || out_names.size() < 2)
        {
            res.error = "Beat model must have one input and beat/downbeat outputs";
            return res;
        }
        res.provider = used_dml ? "DirectML" : "CPU";
        std::fprintf(stderr, "[AutoMix] Beat This! model loaded provider=%s time=%.3fs\n",
                     res.provider.c_str(), load_sec);
        const int chunk_size = 1500;
        const int border = 6;
        const int step_frames = chunk_size - 2 * border;
        std::vector<int> starts;
        for (int start = -border; start < nframes - border; start += step_frames)
            starts.push_back(start);
        if (nframes > step_frames)
            starts.back() = nframes - (chunk_size - border);
        std::vector<float> beat_full((size_t)nframes, -1000.0f);
        std::vector<float> down_full((size_t)nframes, -1000.0f);
        std::vector<std::vector<float>> beat_chunks, down_chunks;
        beat_chunks.reserve(starts.size());
        down_chunks.reserve(starts.size());
        std::vector<float> input((size_t)chunk_size * (size_t)n_mels, 0.0f);
        std::vector<const char *> in_ptrs, out_ptrs;
        for (const auto &s : in_names)
            in_ptrs.push_back(s.c_str());
        for (const auto &s : out_names)
            out_ptrs.push_back(s.c_str());
        Ort::MemoryInfo mem =
            Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::array<int64_t, 3> shape = {1, (int64_t)chunk_size, (int64_t)n_mels};
        const auto run0 = std::chrono::steady_clock::now();
        double infer_sec = 0.0;
        for (int start : starts)
        {
            std::fill(input.begin(), input.end(), 0.0f);
            const int actual_start = std::max(0, start);
            const int actual_end = std::min(start + chunk_size, nframes);
            const int left_pad = std::max(0, -start);
            for (int f = actual_start; f < actual_end; ++f)
            {
                const int dst = left_pad + (f - actual_start);
                if (dst < 0 || dst >= chunk_size)
                    continue;
                std::memcpy(&input[(size_t)dst * (size_t)n_mels],
                            &logmel[(size_t)f * (size_t)n_mels],
                            (size_t)n_mels * sizeof(float));
            }
            std::vector<Ort::Value> inputs;
            inputs.push_back(Ort::Value::CreateTensor<float>(
                mem, input.data(), input.size(), shape.data(), shape.size()));
            const auto ti0 = std::chrono::steady_clock::now();
            std::vector<Ort::Value> outputs = session.Run(
                Ort::RunOptions{nullptr}, in_ptrs.data(), inputs.data(), inputs.size(),
                out_ptrs.data(), out_ptrs.size());
            infer_sec +=
                std::chrono::duration<double>(std::chrono::steady_clock::now() - ti0)
                    .count();
            if (outputs.size() < 2 || !outputs[0].IsTensor() || !outputs[1].IsTensor())
            {
                res.error = "Beat model returned missing outputs";
                return res;
            }
            auto read = [&](const Ort::Value &v, std::vector<float> &out) {
                auto info = v.GetTensorTypeAndShapeInfo();
                const size_t total = info.GetElementCount();
                out.resize(total);
                const float *ptr = v.GetTensorData<float>();
                std::memcpy(out.data(), ptr, total * sizeof(float));
            };
            std::vector<float> b, d;
            read(outputs[0], b);
            read(outputs[1], d);
            if ((int)b.size() < chunk_size)
                b.resize((size_t)chunk_size, -1000.0f);
            if ((int)d.size() < chunk_size)
                d.resize((size_t)chunk_size, -1000.0f);
            beat_chunks.push_back(std::move(b));
            down_chunks.push_back(std::move(d));
        }
        for (int ci = (int)starts.size() - 1; ci >= 0; --ci)
        {
            const int start = starts[(size_t)ci];
            const auto &b = beat_chunks[(size_t)ci];
            const auto &d = down_chunks[(size_t)ci];
            for (int j = border; j < chunk_size - border; ++j)
            {
                const int target = start + j;
                if (target < 0 || target >= nframes)
                    continue;
                beat_full[(size_t)target] = b[(size_t)j];
                down_full[(size_t)target] = d[(size_t)j];
            }
        }
        const double fps = 22050.0 / 441.0;
        postprocess_beat_logits(beat_full, down_full, nframes, fps, res.beats,
                                res.downbeats);
        if (res.beats.empty())
        {
            res.error = "Beat model produced no beats";
            return res;
        }
        if (res.downbeats.empty())
            for (size_t i = 0; i < res.beats.size(); i += 4)
                res.downbeats.push_back(res.beats[i]);
        std::vector<double> diffs;
        for (size_t i = 1; i < res.beats.size(); ++i)
        {
            const double d = res.beats[i] - res.beats[i - 1];
            if (d > 0.15 && d < 2.0)
                diffs.push_back(d);
        }
        if (!diffs.empty())
        {
            std::sort(diffs.begin(), diffs.end());
            const double med = diffs[diffs.size() / 2];
            if (med > 0.05)
                res.bpm = 60.0 / med;
            double sum = 0.0;
            for (double d : diffs)
                sum += d;
            const double mean = sum / (double)diffs.size();
            double var = 0.0;
            for (double d : diffs)
                var += (d - mean) * (d - mean);
            const double cv = std::sqrt(var / (double)diffs.size()) / std::max(1e-6, mean);
            res.confidence = clampd(1.0 - cv * 2.5, 0.35, 1.0);
        }
        const double total_sec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - run0)
                .count();
        std::fprintf(stderr,
                     "[AutoMix] Beat This! chunks=%zu provider=%s load=%.3fs infer=%.3fs "
                     "total=%.3fs beats=%zu downbeats=%zu bpm=%.2f\n",
                     starts.size(), res.provider.c_str(), load_sec, infer_sec, total_sec,
                     res.beats.size(), res.downbeats.size(), res.bpm);
        align::profile_add("beat_this_load", load_sec);
        align::profile_add("beat_this_infer", infer_sec);
        res.ok = true;
    }
    catch (const std::exception &e)
    {
        res.error = e.what();
    }
    return res;
}
#endif

void fill_vocal_bounds(MixAnalysis &a)
{
    if (!a.vocal_density.empty())
    {
        const size_t n = a.vocal_density.size();
        double first = -1.0, last = -1.0;
        for (size_t i = 0; i < n; ++i)
        {
            if (a.vocal_density[i] >= 0.12f)
            {
                if (first < 0.0)
                    first = (double)i;
                last = (double)i + 1.0;
            }
        }
        if (first >= 0.0)
        {
            a.first_vocal_sec = std::max(0.0, first);
            a.last_vocal_sec = std::min(a.duration_sec, last);
        }
        else
        {
            a.first_vocal_sec = -1.0;
            a.last_vocal_sec = -1.0;
        }
    }
}

void compute_sections(MixAnalysis &a, const std::vector<float> &samples)
{
    a.sections.clear();
    const double dur = a.duration_sec;
    if (dur < 8.0 || samples.empty())
        return;
    const int frames = std::max(4, (int)std::ceil(dur / 0.5));
    const int dim = 15;
    std::vector<float> feat((size_t)frames * (size_t)dim, 0.0f);
    (void)samples;
    const int fft_n = 2048;
    align::FftPlan plan((size_t)fft_n);
    std::vector<align::FftComplex> in((size_t)fft_n), out((size_t)fft_n),
        scratch((size_t)fft_n);
    std::vector<double> window((size_t)fft_n);
    for (int i = 0; i < fft_n; ++i)
        window[(size_t)i] =
            0.5 - 0.5 * std::cos(2.0 * kPi * (double)i / (double)(fft_n - 1));
    for (int f = 0; f < frames; ++f)
    {
        std::array<double, 12> chroma{};
        double mag_sum = 0.0, centroid = 0.0, flux = 0.0;
        const double t0 = (double)f * 0.5;
        for (int sub = 0; sub < 2; ++sub)
        {
            const size_t base =
                (size_t)std::max(0.0, (t0 + (double)sub * 0.25) * (double)kSampleRate);
            if (base + (size_t)fft_n > samples.size())
                continue;
            for (int i = 0; i < fft_n; ++i)
                in[(size_t)i] = align::FftComplex(
                    (double)samples[base + (size_t)i] * window[(size_t)i], 0.0);
            plan.transform(in.data(), out.data(), false, scratch);
            for (int b = 2; b < fft_n / 2; ++b)
            {
                const double freq = (double)b * (double)kSampleRate / (double)fft_n;
                const double mag2 = std::norm(out[(size_t)b]);
                const double mag = std::sqrt(mag2);
                mag_sum += mag;
                centroid += mag * freq;
                flux += std::fabs(mag - ((size_t)b < 16 ? 0.0 : 0.0));
                if (freq >= 65.0 && freq <= 2100.0 && mag2 > 1e-10)
                {
                    const double midi = 69.0 + 12.0 * std::log2(freq / 440.0);
                    int pc = (int)std::lround(midi) % 12;
                    if (pc < 0)
                        pc += 12;
                    chroma[(size_t)pc] += mag2;
                }
            }
        }
        double csum = 0.0;
        for (double v : chroma)
            csum += v;
        if (csum > 1e-12)
            for (int k = 0; k < 12; ++k)
                feat[(size_t)f * (size_t)dim + (size_t)k] = (float)(chroma[(size_t)k] / csum);
        const float energy =
            f < (int)a.energy_curve.size() ? a.energy_curve[(size_t)f] : 0.0f;
        const float vocal =
            !a.vocal_density.empty()
                ? a.vocal_density[(size_t)std::min((int)a.vocal_density.size() - 1,
                                                    (int)(t0))]
                : 0.0f;
        feat[(size_t)f * (size_t)dim + 12] = energy;
        feat[(size_t)f * (size_t)dim + 13] = vocal;
        feat[(size_t)f * (size_t)dim + 14] =
            mag_sum > 1e-12f ? (float)(centroid / (mag_sum * 11025.0)) : 0.0f;
    }
    // Normalize non-chroma features across time.
    for (int d = 12; d < dim; ++d)
    {
        double mean = 0.0, var = 0.0;
        for (int f = 0; f < frames; ++f)
            mean += feat[(size_t)f * (size_t)dim + (size_t)d];
        mean /= (double)frames;
        for (int f = 0; f < frames; ++f)
        {
            const double v = feat[(size_t)f * (size_t)dim + (size_t)d] - mean;
            var += v * v;
        }
        const double sd = std::sqrt(var / (double)frames);
        for (int f = 0; f < frames; ++f)
        {
            const double v = (double)feat[(size_t)f * (size_t)dim + (size_t)d] - mean;
            // Constant features carry no boundary information; zero them
            // instead of amplifying floating-point/quantisation noise.
            feat[(size_t)f * (size_t)dim + (size_t)d] =
                sd > 1e-3 * std::max(1.0, std::fabs(mean))
                    ? (float)(v / sd)
                    : 0.0f;
        }
    }
    // Unit-normalised frame features so cosine similarity is a plain dot
    // product during the checkerboard novelty scan.
    std::vector<double> normfeat((size_t)frames * (size_t)dim, 0.0);
    for (int f = 0; f < frames; ++f)
    {
        double ss = 0.0;
        for (int d = 0; d < dim; ++d)
        {
            const double v = feat[(size_t)f * (size_t)dim + (size_t)d];
            ss += v * v;
        }
        const double inv = 1.0 / (std::sqrt(ss) + 1e-9);
        for (int d = 0; d < dim; ++d)
            normfeat[(size_t)f * (size_t)dim + (size_t)d] =
                feat[(size_t)f * (size_t)dim + (size_t)d] * inv;
    }
    const int G = 8;
    std::vector<double> novelty((size_t)frames, 0.0);
    double max_nov = 0.0;
    // Foote checkerboard kernel: positive inside the same half-window,
    // negative across the boundary, Gaussian weighted. Its response peaks
    // where the texture/harmony changes (verse->chorus, drop, breakdown).
    for (int i = G; i < frames - G; ++i)
    {
        double val = 0.0;
        double wsum = 0.0;
        for (int u = -G; u <= G; ++u)
        {
            if (u == 0)
                continue;
            for (int v = -G; v <= G; ++v)
            {
                if (v == 0)
                    continue;
                const double w =
                    std::exp(-(double)(u * u + v * v) / (2.0 * 16.0));
                const double sign = ((u < 0) == (v < 0)) ? 1.0 : -1.0;
                const double *a = &normfeat[(size_t)(i + u) * (size_t)dim];
                const double *b = &normfeat[(size_t)(i + v) * (size_t)dim];
                double dot = 0.0;
                for (int d = 0; d < dim; ++d)
                    dot += a[d] * b[d];
                val += sign * w * dot;
                wsum += w;
            }
        }
        novelty[(size_t)i] = std::max(0.0, val / std::max(1e-9, wsum));
        max_nov = std::max(max_nov, novelty[(size_t)i]);
    }
    double mean = 0.0, var = 0.0;
    for (double v : novelty)
        mean += v;
    mean /= (double)frames;
    for (double v : novelty)
        var += (v - mean) * (v - mean);
    const double sd = std::sqrt(var / (double)frames);
    std::vector<double> bounds;
    bounds.push_back(a.trim_start_sec > 0.0 ? a.trim_start_sec : 0.0);
    double last_b = bounds.front();
    for (int i = G; i < frames - G; ++i)
    {
        const double t = (double)i * 0.5;
        if (t < a.trim_start_sec + 2.0 || t > a.trim_end_sec - 2.0)
            continue;
        const double thr =
            std::max(mean + 0.55 * sd, std::max(0.15 * max_nov, 0.02));
        if (max_nov < 0.02 || novelty[(size_t)i] < thr)
            continue;
        if (novelty[(size_t)i] < novelty[(size_t)(i - 1)] ||
            novelty[(size_t)i] < novelty[(size_t)(i + 1)])
            continue;
        if (t - last_b < 8.0)
            continue;
        double snapped = t;
        if (!a.downbeat_times.empty())
        {
            double best_d = 1e9;
            for (double db : a.downbeat_times)
            {
                if (db < a.trim_start_sec || db > a.trim_end_sec)
                    continue;
                const double d = std::fabs(db - t);
                if (d < best_d && d <= 1.6)
                {
                    best_d = d;
                    snapped = db;
                }
            }
        }
        if (snapped > last_b + 4.0 && snapped < a.trim_end_sec - 2.0)
        {
            bounds.push_back(snapped);
            last_b = snapped;
        }
    }
    if (bounds.size() > 1 && a.trim_end_sec - bounds.back() < 4.0)
        bounds.pop_back();
    bounds.push_back(a.trim_end_sec > 0.0 ? a.trim_end_sec : dur);
    for (size_t i = 0; i + 1 < bounds.size(); ++i)
    {
        MixSection sec;
        sec.start_sec = bounds[i];
        sec.end_sec = bounds[i + 1];
        if (sec.end_sec <= sec.start_sec)
            continue;
        const int f0 = std::clamp((int)(sec.start_sec / 0.5), 0, frames - 1);
        const int f1 = std::clamp((int)(sec.end_sec / 0.5), f0 + 1, frames);
        double e = 0.0, vsum = 0.0;
        double nov = 0.0;
        for (int f = f0; f < f1; ++f)
        {
            e += f < (int)a.energy_curve.size() ? a.energy_curve[(size_t)f] : 0.0;
            if (!a.vocal_density.empty())
                vsum += a.vocal_density[(size_t)std::min(
                    (int)a.vocal_density.size() - 1, f * 2)];
            nov = std::max(nov, novelty[(size_t)std::clamp(f, 0, frames - 1)]);
        }
        sec.energy = (float)(e / (double)std::max(1, f1 - f0));
        sec.novelty = max_nov > 1e-9 ? (float)(nov / max_nov) : 0.0f;
        if (i == 0)
            sec.label_hint = "intro";
        else if (i + 2 == bounds.size())
            sec.label_hint = "outro";
        else if (sec.energy < 0.45f)
            sec.label_hint = "breakdown";
        else
            sec.label_hint = "body";
        a.sections.push_back(std::move(sec));
    }
}

void compute_mix_cues(MixAnalysis &a, const std::vector<float> &samples)
{
    (void)samples;
    const double dur = a.duration_sec;
    const double in_floor = a.trim_start_sec;
    const double in_ceiling = std::max(in_floor, a.trim_end_sec);
    auto nearest_bar = [&](double target, double lo, double hi) -> double {
        double best = clampd(target, lo, hi);
        double best_d = 1e9;
        const auto &grid = !a.downbeat_times.empty() ? a.downbeat_times : a.beat_times;
        for (double t : grid)
        {
            if (t < lo - 0.05 || t > hi + 0.05)
                continue;
            const double d = std::fabs(t - target);
            if (d < best_d)
            {
                best_d = d;
                best = t;
            }
        }
        return clampd(best, lo, hi);
    };

    // Mix-in: never cut off a first verse. If vocals begin immediately (or
    // within the first couple of seconds), start at trim_start; otherwise snap
    // to a bar-1 groove before the first vocal entry.
    if (a.first_vocal_sec >= 0.0 &&
        a.first_vocal_sec <= a.trim_start_sec + 2.5)
    {
        a.mix_in_sec = a.trim_start_sec;
    }
    else if (a.first_vocal_sec >= 0.0)
    {
        const double latest = std::min(a.trim_end_sec - 0.5, a.first_vocal_sec - 0.25);
        const double earliest = a.trim_start_sec;
        if (latest > earliest + 0.5)
            a.mix_in_sec = nearest_bar(earliest, earliest, latest);
        else
            a.mix_in_sec = a.trim_start_sec;
    }
    else
    {
        double snap = a.trim_start_sec;
        const auto &grid = !a.downbeat_times.empty() ? a.downbeat_times : a.beat_times;
        for (double t : grid)
        {
            if (t >= a.trim_start_sec - 0.05)
            {
                snap = std::max(a.trim_start_sec, t);
                break;
            }
        }
        const double max_in =
            a.trim_start_sec + std::max(8.0, (a.trim_end_sec - a.trim_start_sec) * 0.25);
        if (snap > max_in)
            snap = a.trim_start_sec;
        a.mix_in_sec = clampd(snap, 0.0, std::max(0.0, dur - 0.1));
    }

    // Mix-out: prefer the fade after the last high-energy hook or a
    // breakdown/outro phrase boundary; never chop the last chorus just after
    // vocals have entered toward the end.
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
    // Prefer a section boundary near the candidate when present.
    if (!a.sections.empty())
    {
        double best = candidate, best_d = 1e9;
        for (const MixSection &sec : a.sections)
        {
            if (sec.start_sec < a.trim_start_sec + 4.0 || sec.end_sec > in_ceiling)
                continue;
            const double d = std::fabs(sec.start_sec - candidate);
            if (d < best_d && d <= 12.0)
            {
                best_d = d;
                best = sec.start_sec;
            }
        }
        candidate = best;
    }
    const double upper = std::max(in_floor + 1.0, a.trim_end_sec - 2.0);
    candidate = clampd(candidate, in_floor + 1.0, upper);
    candidate = nearest_bar(candidate, in_floor + 0.5, upper);
    if (a.last_vocal_sec >= 0.0 && a.last_vocal_sec < a.trim_end_sec - 2.0 &&
        candidate < a.last_vocal_sec)
    {
        candidate = nearest_bar(a.last_vocal_sec + 0.25, in_floor + 0.5, upper);
    }
    if (candidate > a.trim_end_sec - 1.5)
        candidate = std::max(in_floor + 0.5, a.trim_end_sec - 2.0);
    a.mix_out_sec = clampd(candidate, 0.0, std::max(0.0, dur - 0.5));
    if (a.mix_out_sec <= a.mix_in_sec + 1.0)
        a.mix_out_sec = clampd(std::max(a.mix_in_sec + 2.0, dur - 2.0), 0.0,
                               std::max(0.0, dur - 0.5));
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
    case TransitionMode::SimpleCrossfade: return "Crossfade";
    case TransitionMode::TrimCrossfade: return "SmartTrimFade";
    case TransitionMode::BeatMatch: return "BeatMatchPhrase";
    case TransitionMode::SmoothFilterFade: return "SmoothFilterFade";
    }
    return "Crossfade";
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
    json += ",\"analyzer_schema_version\":" + std::to_string(a.analyzer_schema_version);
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
    std::snprintf(buf, sizeof(buf), "%.4f", a.first_vocal_sec);
    json += ",\"first_vocal_sec\":" + std::string(buf);
    std::snprintf(buf, sizeof(buf), "%.4f", a.last_vocal_sec);
    json += ",\"last_vocal_sec\":" + std::string(buf);
    json += ",\"sections\":[";
    for (size_t i = 0; i < a.sections.size(); ++i)
    {
        if (i)
            json += ",";
        const MixSection &sec = a.sections[i];
        char sbuf[192];
        std::snprintf(sbuf, sizeof(sbuf),
                      "{\"start_sec\":%.4f,\"end_sec\":%.4f,\"energy\":%.4f,"
                      "\"novelty\":%.4f,\"label_hint\":\"%s\"}",
                      sec.start_sec, sec.end_sec, (double)sec.energy,
                      (double)sec.novelty, json_escape(sec.label_hint).c_str());
        json += sbuf;
    }
    json += "]";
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
    out.analyzer_schema_version =
        root.get("analyzer_schema_version").is_number()
            ? (int)root.get("analyzer_schema_version").as_int(0)
            : out.schema_version;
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
    out.first_vocal_sec = root.get("first_vocal_sec").as_double(-1.0);
    out.last_vocal_sec = root.get("last_vocal_sec").as_double(-1.0);
    out.sections.clear();
    const jsonv::Value &sections = root.get("sections");
    if (sections.is_array())
    {
        for (const jsonv::Value &sv : sections.items())
        {
            if (!sv.is_object())
                continue;
            MixSection sec;
            sec.start_sec = sv.get("start_sec").as_double(0.0);
            sec.end_sec = sv.get("end_sec").as_double(sec.start_sec);
            sec.energy = (float)sv.get("energy").as_double(0.0);
            sec.novelty = (float)sv.get("novelty").as_double(0.0);
            sec.label_hint = sv.str("label_hint");
            if (sec.end_sec > sec.start_sec)
                out.sections.push_back(std::move(sec));
        }
    }
    out.mix_out_sec = root.get("mix_out_sec").as_double(0.0);
    out.mix_in_sec = root.get("mix_in_sec").as_double(0.0);
    if (out.schema_version <= 0 || !std::isfinite(out.duration_sec) ||
        out.duration_sec <= 0.0 || !std::isfinite(out.bpm) ||
        !std::isfinite(out.bpm_confidence) || !std::isfinite(out.mix_out_sec) ||
        !std::isfinite(out.mix_in_sec) || !std::isfinite(out.trim_start_sec) ||
        !std::isfinite(out.trim_end_sec))
    {
        error = "Mix analysis JSON is missing required or finite fields";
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
    if (out.schema_version != kSchemaVersion ||
        out.analyzer_schema_version != kAnalyzerSchemaVersion ||
        out.audio_fingerprint != fp)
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
           cached.analyzer_schema_version == kAnalyzerSchemaVersion &&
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
    std::string beat_backend = options.beat_backend;
    for (char &c : beat_backend)
        c = (char)std::tolower((unsigned char)c);
    const bool want_dsp = beat_backend == "dsp" || beat_backend == "builtin" ||
                          beat_backend == "off";
    std::string beat_model = options.beat_model.empty()
                                 ? default_beat_model_path()
                                 : options.beat_model;
    if (want_dsp)
        beat_model.clear();
    if (options.require_gpu)
    {
        if (want_dsp)
        {
            error = "--require-gpu rejects --beat-backend dsp";
            return false;
        }
        if (beat_model.empty() || !std::filesystem::is_regular_file(beat_model, ec))
        {
            error = "--require-gpu requires a Beat This! model file";
            return false;
        }
        std::string ep_l = options.ep;
        for (char &c : ep_l)
            c = (char)std::tolower((unsigned char)c);
        if (!(ep_l.empty() || ep_l == "auto" || ep_l == "dml"))
        {
            error = "--require-gpu rejects --ep " + options.ep;
            return false;
        }
    }
    const std::string beat_id = beat_model_id_for(beat_model);
    const std::string cache_path =
        mix_cache_path(fp, beat_id);
    // --require-gpu must actually exercise the GPU path; never satisfy it
    // from a cached sidecar without running DirectML.
    if (!options.force && !options.require_gpu)
    {
        const std::string text = read_all(cache_path);
        if (!text.empty())
        {
            MixAnalysis cached;
            std::string perr;
            if (parse_mix_analysis_json(text, cached, perr) &&
                cached.schema_version == kSchemaVersion &&
                cached.analyzer_schema_version == kAnalyzerSchemaVersion &&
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
    out.analyzer_schema_version = kAnalyzerSchemaVersion;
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
        BeatOnnxResult br = run_beat_this_onnx(beat_model, samples, options);
        if (br.ok && !br.beats.empty())
        {
            out.beat_times = std::move(br.beats);
            out.downbeat_times = std::move(br.downbeats);
            out.beat_source = "beat-this-onnx";
            if (br.bpm > 0.0)
                out.bpm = br.bpm;
            out.bpm_confidence = std::max(0.55, br.confidence);
        }
        else
        {
            if (options.require_gpu && !br.error.empty())
            {
                error = "Beat This! GPU analysis failed: " + br.error;
                return false;
            }
            std::fprintf(stderr, "[AutoMix] Beat This! fallback to DSP: %s\n",
                         br.error.c_str());
        }
    }
    else if (!want_dsp && !beat_model.empty())
    {
        std::fprintf(stderr, "[AutoMix] Beat This! model missing (%s); using DSP\n",
                     beat_model.c_str());
    }
#else
    (void)beat_model;
#endif
    if (beat_model.empty() && !want_dsp)
    {
        std::fprintf(stderr, "[AutoMix] no Beat This! model configured; using built-in DSP\n");
    }

    if (progress)
        progress("Cue points", 88);
    try_vocal_density(out, options.audio_path, fp);
    fill_vocal_bounds(out);
    compute_sections(out, samples);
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
    const double p = clampd(progress, 0.0, 1.0);
    st.incoming_speed = speed_at_progress(plan.target_speed_ratio, user_speed, p);
    if (plan.use_bass_swap)
    {
        const double out_cut = clampd((p - 0.35) / 0.15, 0.0, 1.0);
        const double in_open = clampd((p - 0.50) / 0.15, 0.0, 1.0);
        st.outgoing_low_db = -12.0 * out_cut;
        st.incoming_low_db = -12.0 * (1.0 - in_open);
        st.bass_swap = true;
    }
    if (plan.use_vocal_dip)
    {
        // Duck the outgoing deck in a smooth bell around the middle of the
        // blend so its vocal tail doesn't collide with the incoming vocal.
        const double x = clampd((p - 0.5) / 0.38, -1.0, 1.0);
        const double bell = 0.5 + 0.5 * std::cos(x * kPi);
        st.outgoing_gain = 1.0 - 0.32 * bell; // ~ -3.4 dB at the midpoint
        st.vocal_dip = true;
    }
    st.warm_filter = plan.use_warm_filter;
    return st;
}

RuntimeMixState reset_runtime_state(double user_speed)
{
    RuntimeMixState st;
    st.incoming_speed = user_speed;
    st.outgoing_low_db = 0.0;
    st.incoming_low_db = 0.0;
    st.outgoing_gain = 1.0;
    st.incoming_gain = 1.0;
    st.bass_swap = false;
    st.vocal_dip = false;
    st.warm_filter = false;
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
std::deque<std::string> g_log_ring;

void append_line_locked(const std::string &line)
{
    if (line.empty())
        return;
    g_log_ring.push_back(line);
    while (g_log_ring.size() > 60)
        g_log_ring.pop_front();
}

TransitionPlan make_simple(const PlannerInput &in, const char *reason)
{
    double out_dur = in.out_duration_sec;
    if ((!std::isfinite(out_dur) || out_dur <= 0.0) && in.out &&
        std::isfinite(in.out->duration_sec))
        out_dur = in.out->duration_sec;
    if (!std::isfinite(out_dur) || out_dur < 0.0)
        out_dur = 0.0;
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
    double out_dur = in.out_duration_sec > 0.0 && std::isfinite(in.out_duration_sec)
                         ? in.out_duration_sec
                         : (o && std::isfinite(o->duration_sec) ? o->duration_sec : 0.0);
    double in_dur = in.in_duration_sec > 0.0 && std::isfinite(in.in_duration_sec)
                        ? in.in_duration_sec
                        : (i && std::isfinite(i->duration_sec) ? i->duration_sec : 0.0);
    if (!o || !i || !std::isfinite(out_dur) || !std::isfinite(in_dur) ||
        out_dur <= 0.0 || in_dur <= 0.0)
        return make_simple(in, reason);
    const double o_trim_end =
        std::isfinite(o->trim_end_sec) && o->trim_end_sec > 0.0 ? o->trim_end_sec
                                                                 : out_dur;
    const double i_trim_start =
        std::isfinite(i->trim_start_sec) && i->trim_start_sec > 0.0
            ? i->trim_start_sec
            : 0.0;
    const double out_trim = in.trim_silence
                                ? clampd(o_trim_end, 0.0, out_dur)
                                : out_dur;
    const double in_trim = in.trim_silence
                               ? clampd(i_trim_start, 0.0, std::max(0.0, in_dur - 0.2))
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
    if (!std::isfinite(t))
        t = 0.0;
    if (!std::isfinite(limit) || limit < 0.0)
        limit = 0.0;
    double best = clampd(t, 0.0, std::max(0.0, limit - 0.05));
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

double average_energy_curve(const MixAnalysis *a)
{
    if (!a || a->energy_curve.empty())
        return 0.5;
    double sum = 0.0;
    int count = 0;
    for (float v : a->energy_curve)
    {
        if (std::isfinite((double)v))
        {
            sum += (double)v;
            ++count;
        }
    }
    return count > 0 ? sum / (double)count : 0.5;
}

double first_vocal_of(const MixAnalysis &a)
{
    if (a.first_vocal_sec >= 0.0)
        return a.first_vocal_sec;
    if (!a.vocal_density.empty())
    {
        for (size_t i = 0; i < a.vocal_density.size(); ++i)
            if (a.vocal_density[i] >= 0.12f)
                return (double)i;
    }
    return -1.0;
}

double last_vocal_of(const MixAnalysis &a)
{
    if (a.last_vocal_sec >= 0.0)
        return a.last_vocal_sec;
    if (!a.vocal_density.empty())
    {
        for (size_t i = a.vocal_density.size(); i-- > 0;)
            if (a.vocal_density[i] >= 0.12f)
                return (double)i + 1.0;
    }
    return -1.0;
}

double vocal_clash_score_at(const MixAnalysis &o, const MixAnalysis &i,
                            double out_start, double in_start, double dur)
{
    if (!std::isfinite(dur) || !std::isfinite(out_start) ||
        !std::isfinite(in_start) || dur <= 0.0)
        return 0.0;
    const double out_end = last_vocal_of(o);
    const double in_begin = first_vocal_of(i);
    if (out_end < 0.0 || in_begin < 0.0)
        return 0.0;
    // Active vocal intervals relative to the transition start.
    const double out_active_end = std::min(dur, out_end - out_start);
    if (out_active_end <= 0.0)
        return 0.0;
    const double in_active_start = std::max(0.0, in_begin - in_start);
    if (in_active_start >= out_active_end)
        return 0.0;
    const double overlap = std::min(out_active_end, dur) - in_active_start;
    return clampd(overlap / dur, 0.0, 1.0);
}

TransitionPlan plan_transition(const PlannerInput &in)
{
    double out_dur = in.out_duration_sec;
    double in_dur = in.in_duration_sec;
    if ((!std::isfinite(out_dur) || out_dur <= 0.0) && in.out)
        out_dur = in.out->duration_sec;
    if ((!std::isfinite(in_dur) || in_dur <= 0.0) && in.in)
        in_dur = in.in->duration_sec;
    if (!std::isfinite(out_dur) || out_dur < 0.0)
        out_dur = 0.0;
    if (!std::isfinite(in_dur) || in_dur < 0.0)
        in_dur = 0.0;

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
    if (!std::isfinite(o.duration_sec) || !std::isfinite(i.duration_sec) ||
        o.duration_sec <= 0.0 || i.duration_sec <= 0.0)
        return make_simple(in, "invalid mix analysis");

    if (!std::isfinite(o.bpm) || !std::isfinite(i.bpm) || o.bpm <= 0.0 ||
        i.bpm <= 0.0)
        return make_simple(in, "missing BPM analysis");
    if (!std::isfinite(o.bpm_confidence) || !std::isfinite(i.bpm_confidence))
        return make_simple(in, "invalid beat confidence");
    if (o.bpm_confidence < kHighBeatConfidence ||
        i.bpm_confidence < kHighBeatConfidence)
        return make_simple(in, "low beat confidence: plain crossfade");

    const double o_mix_out =
        std::isfinite(o.mix_out_sec) && o.mix_out_sec > 0.0 ? o.mix_out_sec : 0.0;
    const double o_energy = average_energy_curve(&o);
    const double i_energy = average_energy_curve(&i);

    if (in.fullscreen_video || std::fabs(in.playback_speed - 1.0) > 1e-4)
        return make_trim(in, "video/custom speed: smart trim fade");

    const double key_score = camelot_compatibility(o.camelot, i.camelot);
    const TempoMatch match = choose_tempo_ratio(o.bpm, i.bpm, in.max_tempo_shift_pct);
    if (!match.within_threshold)
        return make_trim(in, "tempo gap exceeds threshold: smart trim fade");
    if (key_score < 0.45)
        return make_trim(in, "clashing keys: smart trim fade");

    const double avg_energy = 0.5 * (o_energy + i_energy);
    const bool tempo_neutral = std::fabs(match.ratio - 1.0) <= 0.02;

    if (tempo_neutral && avg_energy < 0.45)
    {
        // SmoothFilterFade: similar low-energy/acoustic mood where stretching
        // would sound artificial. No tempo shift, no loops, equal-power fade.
        double dur = 6.0;
        if (in.transition_length == 1)
            dur = 4.0;
        else if (in.transition_length == 2)
            dur = 6.0;
        else if (in.transition_length == 3)
            dur = 8.0;
        if (out_dur > 0.0)
            dur = std::min(dur, std::max(2.0, out_dur * 0.75));
        dur = clampd(dur, 2.0, 8.0);
        double out_start = o_mix_out > 0.0 ? o_mix_out
                                           : std::max(0.0, out_dur - dur);
        out_start = clampd(out_start, 0.0, std::max(0.0, out_dur - dur));
        const double i_mix_in =
            std::isfinite(i.mix_in_sec) && i.mix_in_sec > 0.0 ? i.mix_in_sec : 0.0;
        double in_start = snap_to_incoming_grid(i, i_mix_in, in_dur);
        double clash = vocal_clash_score_at(o, i, out_start, in_start, dur);
        if (clash > 0.35)
        {
            const double last_v = last_vocal_of(o);
            if (last_v > 0.0)
            {
                const double alt = clampd(std::max(out_start, last_v + 0.15), 0.0,
                                          std::max(0.0, out_dur - dur));
                const double alt_clash =
                    vocal_clash_score_at(o, i, alt, in_start, dur);
                if (alt_clash < clash)
                {
                    out_start = alt;
                    clash = alt_clash;
                }
            }
        }
        TransitionPlan p;
        p.mode = TransitionMode::SmoothFilterFade;
        p.out_start_sec = out_start;
        p.in_start_sec = in_start;
        p.duration_sec = dur;
        p.target_speed_ratio = 1.0;
        p.bar_count = 0;
        p.use_bass_swap = false;
        p.use_vocal_dip = clash > 0.25;
        p.use_warm_filter = true;
        p.vocal_clash_score = clash;
        p.compatibility_score =
            clampd(0.6 * key_score + 0.4 * (1.0 - std::min(1.0, clash)), 0.0, 1.0);
        p.reason = "smooth filter fade (low-energy tempo-neutral)";
        return p;
    }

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
        else if (key_score >= 0.55)
            bars = 8;
        else
            bars = 4;
    }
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
    double out_start = o_mix_out;
    if (out_start <= 0.0)
        out_start = std::max(0.0, out_dur - duration);
    out_start = clampd(out_start, 0.0, std::max(0.0, out_dur - duration));
    const double i_mix_in =
        std::isfinite(i.mix_in_sec) && i.mix_in_sec > 0.0 ? i.mix_in_sec : 0.0;
    double in_start = snap_to_incoming_grid(i, i_mix_in, in_dur);
    double clash = vocal_clash_score_at(o, i, out_start, in_start, duration);
    if (clash > 0.35)
    {
        // Slide the fade toward the outgoing vocal tail when that clearly
        // reduces clash (within the allowed phrase window); otherwise shorten
        // the overlap and mark the optional vocal-pocket dip.
        const double last_v = last_vocal_of(o);
        if (last_v > 0.0)
        {
            const double alt = clampd(std::max(out_start, last_v + 0.15), 0.0,
                                      std::max(0.0, out_dur - duration));
            const double alt_clash = vocal_clash_score_at(o, i, alt, in_start, duration);
            if (alt_clash + 0.05 < clash)
            {
                out_start = alt;
                clash = alt_clash;
            }
        }
        if (clash > 0.45)
        {
            const double shorter = std::max(1.5, duration * 0.7);
            const double short_clash =
                vocal_clash_score_at(o, i, out_start, in_start, shorter);
            if (short_clash < clash)
            {
                duration = shorter;
                clash = short_clash;
                bars = std::max(1.0, std::round(duration / (4.0 * 60.0 / o.bpm)));
                out_start = clampd(out_start, 0.0, std::max(0.0, out_dur - duration));
            }
        }
    }
    TransitionPlan p;
    p.mode = TransitionMode::BeatMatch;
    p.bar_count = (int)bars;
    p.duration_sec = duration;
    p.out_start_sec = out_start;
    p.in_start_sec = in_start;
    p.target_speed_ratio = match.ratio;
    p.use_bass_swap = in.bass_swap_enabled && in.bass_swap_supported;
    p.use_vocal_dip = clash > 0.25;
    p.use_stem_bridge = false; // optional Signalsmith stem-bridge is opt-in/deferred
    p.vocal_clash_score = clash;
    p.compatibility_score =
        clampd(0.45 * key_score + 0.35 * std::min(o.bpm_confidence, i.bpm_confidence) +
                   0.20 * (1.0 - clash),
               0.0, 1.0);
    p.reason = "beat match phrase";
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

void push_log_line(const std::string &line)
{
    std::lock_guard<std::mutex> lock(g_last_decision_mutex);
    append_line_locked(line);
}

std::vector<std::string> recent_log_lines(int max_lines)
{
    std::lock_guard<std::mutex> lock(g_last_decision_mutex);
    if (max_lines <= 0 || g_log_ring.empty())
        return {};
    const size_t n = std::min(g_log_ring.size(), (size_t)max_lines);
    return std::vector<std::string>(g_log_ring.end() - (ptrdiff_t)n, g_log_ring.end());
}

std::string format_mix_snapshot(const MixAnalysis *a, const MixAnalysis *b,
                                const TransitionPlan &plan, const char *state)
{
    std::string out = "state=";
    out += state ? state : "Idle";
    out += " profile=";
    out += mode_name(plan.mode);
    out += " reason=";
    out += plan.reason;
    out += " out_start=" + std::to_string(plan.out_start_sec);
    out += " in_start=" + std::to_string(plan.in_start_sec);
    out += " fade=" + std::to_string(plan.duration_sec);
    out += " ratio=" + std::to_string(plan.target_speed_ratio);
    out += " bars=" + std::to_string(plan.bar_count);
    out += " clash=" + std::to_string(plan.vocal_clash_score);
    auto describe = [](const char *label, const MixAnalysis *m) {
        std::string s = std::string(" | ") + label + ":";
        if (!m)
            return s + "MISSING";
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "bpm=%.2f conf=%.2f key=%s/%s source=%s/%s trim=%.1f..%.1f "
                      "mix=%.1f..%.1f vocal=%.1f..%.1f beats=%zu downbeats=%zu "
                      "sections=%zu",
                      m->bpm, m->bpm_confidence, m->key.c_str(), m->camelot.c_str(),
                      m->beat_source.c_str(), m->key_source.c_str(),
                      m->trim_start_sec, m->trim_end_sec, m->mix_in_sec,
                      m->mix_out_sec, m->first_vocal_sec, m->last_vocal_sec,
                      m->beat_times.size(), m->downbeat_times.size(),
                      m->sections.size());
        return s + buf;
    };
    out += describe("A", a);
    out += describe("B", b);
    return out;
}

std::string format_planner_checklist(const PlannerInput &in,
                                     const TransitionPlan &plan)
{
    std::string out;
    auto row = [&](const char *name, bool pass) {
        out += name;
        out += pass ? "=PASS " : "=FAIL ";
    };
    row("analysis", in.out && in.in);
    row("beat_confidence", in.out && in.in &&
                               in.out->bpm_confidence >= kHighBeatConfidence &&
                               in.in->bpm_confidence >= kHighBeatConfidence);
    row("album_order", !(in.respect_album_order && in.same_album_consecutive));
    row("exclusive", !in.exclusive_audio);
    row("podcast_or_long", !in.podcast && !in.long_mix);
    row("fallback_is_not_gapless", plan.mode != TransitionMode::Gapless);
    out += "mode=";
    out += mode_name(plan.mode);
    return out;
}

} // namespace automix
