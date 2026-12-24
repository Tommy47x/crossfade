#include "ui_audio_reactive.h"

// Linux/macOS capture the PulseAudio/PipeWire monitor through `parec`.
// Windows captures the default render endpoint through WASAPI loopback.
// Both feed the same 8 kHz mono analyser, so the visuals are identical.
#if defined(__unix__) || defined(__APPLE__)
#define CF_AUDIO_POSIX 1
#elif defined(_WIN32)
#define CF_AUDIO_WASAPI 1
#endif

#if defined(CF_AUDIO_POSIX) || defined(CF_AUDIO_WASAPI)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#if defined(CF_AUDIO_POSIX)
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <cstdint>
#include <cstring>
#include <vector>
#endif

namespace
{
constexpr int kRate = 8000;
constexpr int kBlock = 160; // 20 ms

struct Shared
{
    std::atomic<float> rms{0.0f};
    std::atomic<float> bass{0.0f};
    std::atomic<float> mid{0.0f};
    std::atomic<float> treble{0.0f};
    std::atomic<float> instrument{0.0f};
    std::atomic<float> density{0.0f};
    std::atomic<float> beat{0.0f};
    std::atomic<float> pluck{0.0f};
    std::atomic<bool> active{false};
};

Shared g_shared;
std::atomic<float> g_volume{1.0f};
std::atomic<bool> g_running{false};
std::atomic<bool> g_finished{true};
std::thread g_thread;

float clamp01(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

void publish(float rms, float bass, float mid, float treble, float instrument,
             float density, float beat, float pluck, bool active)
{
    g_shared.rms.store(rms, std::memory_order_relaxed);
    g_shared.bass.store(bass, std::memory_order_relaxed);
    g_shared.mid.store(mid, std::memory_order_relaxed);
    g_shared.treble.store(treble, std::memory_order_relaxed);
    g_shared.instrument.store(instrument, std::memory_order_relaxed);
    g_shared.density.store(density, std::memory_order_relaxed);
    g_shared.beat.store(beat, std::memory_order_relaxed);
    g_shared.pluck.store(pluck, std::memory_order_relaxed);
    g_shared.active.store(active, std::memory_order_relaxed);
}

// Capture backends that do not run the full analyser (or are resetting after
// a capture failure) still publish the core bands. The immersive extra bands
// fall back to zero.
void publish(float rms, float bass, float mid, float treble, float beat, bool active)
{
    publish(rms, bass, mid, treble, 0.0f, 0.0f, beat, 0.0f, active);
}

// ----------------------------------------------------------------------
// Shared analyser
//
// One-pole split points for 8 kHz, loudness smoothing, and the bass
// transient beat detector. Both capture backends deliver kBlock mono
// samples, so the numbers reaching the UI are the same on every platform.
// ----------------------------------------------------------------------
struct Analyzer
{
    static constexpr float kDt = (float)kBlock / (float)kRate;
    float a_low = 1.0f - std::exp(-2.0f * 3.14159265f * 160.0f / (float)kRate);
    float a_high = 1.0f - std::exp(-2.0f * 3.14159265f * 2000.0f / (float)kRate);
    // Guitar/keys live above the kick but below the air band. A narrower
    // 320 Hz .. 2.5 kHz slice stops bass notes from dominating the loader,
    // while still catching the body and first harmonics of a strum.
    float a_inst_low = 1.0f - std::exp(-2.0f * 3.14159265f * 320.0f / (float)kRate);
    float a_inst_high = 1.0f - std::exp(-2.0f * 3.14159265f * 2500.0f / (float)kRate);

    float s_rms = 0.0f, s_bass = 0.0f, s_mid = 0.0f, s_treble = 0.0f;
    float s_instrument = 0.0f, s_density = 0.0f, s_beat = 0.0f, s_pluck = 0.0f;
    float bass_avg = 0.0f, inst_avg = 0.0f;
    float agc_gain = 1.0f;
    double last_beat = 0.0, last_pluck = 0.0;

    float feed(const float *s, int n)
    {
        if (n <= 0)
            return 0.0f;
        const float vol = g_volume.load(std::memory_order_relaxed);
        const float vol_gain = (vol <= 0.005f)
                                   ? 0.0f
                                   : std::min(16.0f, 1.0f / std::max(vol, 0.04f));
        float raw_e = 0.0f;
        for (int i = 0; i < n; ++i)
        {
            const float xs = s[i] * vol_gain;
            raw_e += xs * xs;
        }
        const float raw_rms = std::sqrt(raw_e / (float)n);
        if (raw_rms > 0.0015f)
        {
            const float target_agc = std::clamp(0.18f / raw_rms, 1.0f, 4.0f);
            agc_gain += (target_agc - agc_gain) * 0.06f;
        }
        else
        {
            agc_gain += (1.0f - agc_gain) * 0.06f;
        }
        const float total_gain = vol_gain * agc_gain;

        float e_full = 0.0f, e_low = 0.0f, e_mid = 0.0f, e_high = 0.0f;
        float e_inst = 0.0f;
        float lp = 0.0f, lp2 = 0.0f, ilp = 0.0f, ilp2 = 0.0f;
        float prev = 0.0f;
        int crossings = 0;
        for (int i = 0; i < n; ++i)
        {
            const float x = s[i] * total_gain;
            if ((x >= 0.0f) != (prev >= 0.0f))
                ++crossings;
            prev = x;
            lp += (x - lp) * a_low;
            lp2 += (x - lp2) * a_high;
            ilp += (x - ilp) * a_inst_low;
            ilp2 += (x - ilp2) * a_inst_high;
            const float low = lp;
            const float high = x - lp2;
            const float mid = lp2 - lp;
            const float instrument = ilp2 - ilp;
            e_full += x * x;
            e_low += low * low;
            e_mid += mid * mid;
            e_high += high * high;
            e_inst += instrument * instrument;
        }

        const float inv = 1.0f / (float)n;
        const float inst_rms = std::sqrt(e_full * inv) / 0.35f;
        const float inst_bass = std::sqrt(e_low * inv) * 4.2f;
        const float inst_mid = std::sqrt(e_mid * inv) * 2.2f;
        const float inst_treble = std::sqrt(e_high * inv) * 2.6f;
        // A higher gain than the broad mid band lets a quiet guitar sit in
        // the same visual range as a full mix. The immersive view applies
        // its own slow per-track reference on top of this, so loud rows do
        // not flatten the whole song.
        const float inst_instrument = std::sqrt(e_inst * inv) * 5.2f;
        // Crossings per sample maps to visual ripple density. Around 0.30
        // is a busy full-range block; quiet or bass-only blocks sit much
        // lower and therefore draw fewer peaks.
        const float inst_density = ((float)crossings * inv) / 0.30f;

        const float attack = 1.0f - std::exp(-kDt / 0.045f);
        const float release = 1.0f - std::exp(-kDt / 0.30f);
        auto follow = [&](float &state, float v) {
            v = clamp01(v);
            state += (v - state) * (v > state ? attack : release);
        };
        follow(s_rms, inst_rms);
        follow(s_bass, inst_bass);
        follow(s_mid, inst_mid);
        follow(s_treble, inst_treble);
        // Guitar band follows faster than the broad mid band so a strum
        // has a visible attack, but still releases slowly enough to hold
        // the ribbon between plucks.
        const float inst_attack = 1.0f - std::exp(-kDt / 0.030f);
        const float inst_release = 1.0f - std::exp(-kDt / 0.22f);
        s_instrument += (clamp01(inst_instrument) - s_instrument) *
                        (inst_instrument > s_instrument ? inst_attack
                                                        : inst_release);
        const float d_attack = 1.0f - std::exp(-kDt / 0.06f);
        const float d_release = 1.0f - std::exp(-kDt / 0.25f);
        s_density += (clamp01(inst_density) - s_density) *
                     (inst_density > s_density ? d_attack : d_release);

        // Bass envelope with a simple transient detector + decaying pulse.
        bass_avg += (inst_bass - bass_avg) * 0.035f;
        const double now = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (inst_bass > bass_avg * 1.55f + 0.035f && inst_bass > 0.06f &&
            now - last_beat > 0.20)
        {
            s_beat = 1.0f;
            last_beat = now;
        }
        s_beat *= std::exp(-kDt * 6.5f);

        // Plucked/strummed instruments rise faster than a sustained vocal
        // or pad. Detect a local rise in the guitar band and keep a short
        // decaying pulse; this is what makes a quiet guitar intro feel
        // active without turning every drum hit into a "guitar" event.
        inst_avg += (inst_instrument - inst_avg) * 0.045f;
        if (inst_instrument > inst_avg * 1.30f + 0.020f &&
            inst_instrument > 0.045f && now - last_pluck > 0.11)
        {
            s_pluck = 1.0f;
            last_pluck = now;
        }
        s_pluck *= std::exp(-kDt * 5.5f);

        publish(clamp01(s_rms), clamp01(s_bass), clamp01(s_mid),
                clamp01(s_treble), clamp01(s_instrument),
                clamp01(s_density), clamp01(s_beat), clamp01(s_pluck),
                true);
        return clamp01(inst_rms);
    }
};

#if defined(CF_AUDIO_POSIX)

// ----------------------------------------------------------------------
// Monitor capture (POSIX)
//
// `parec` gives us the default sink's monitor as raw s16 mono at 8 kHz:
// enough bandwidth for loudness and broad bands, cheap enough for a UI
// thread to digest. If PulseAudio/PipeWire or parec is unavailable the
// thread simply reports inactive and every visual falls back to idle.
// ----------------------------------------------------------------------

std::string trim_line(std::string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t'))
        ++a;
    return s.substr(a);
}

std::string default_monitor_device()
{
    FILE *pipe = popen("pactl get-default-sink 2>/dev/null", "r");
    if (!pipe)
        return std::string();
    char buf[256] = {0};
    std::string sink;
    if (fgets(buf, sizeof(buf), pipe))
        sink = trim_line(buf);
    pclose(pipe);
    if (sink.empty())
        return std::string();
    return sink + ".monitor";
}

// Fork parec and return the read end of its stdout, or -1.
int spawn_parec(const std::string &device, pid_t &pid)
{
    int fds[2];
    if (pipe(fds) != 0)
        return -1;

    pid = fork();
    if (pid < 0)
    {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }

    if (pid == 0)
    {
        dup2(fds[1], STDOUT_FILENO);
        const int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        if (!device.empty())
        {
            const std::string arg = "--device=" + device;
            execlp("parec", "parec", "--format=s16le", "--rate=8000",
                   "--channels=1", "--latency-msec=40", arg.c_str(),
                   (char *)nullptr);
        }
        else
        {
            execlp("parec", "parec", "--format=s16le", "--rate=8000",
                   "--channels=1", "--latency-msec=40", "@DEFAULT_MONITOR@",
                   (char *)nullptr);
        }
        _exit(127);
    }

    close(fds[1]);
    return fds[0];
}

void worker_posix()
{
    const std::string device = default_monitor_device();
    Analyzer analyzer;

    while (g_running.load(std::memory_order_relaxed))
    {
        pid_t pid = -1;
        const int fd = spawn_parec(device, pid);
        if (fd < 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        int16_t buf[kBlock * 2];
        size_t have = 0;
        bool got_any = false;

        while (g_running.load(std::memory_order_relaxed))
        {
            const ssize_t n = read(fd, (char *)buf + have,
                                   sizeof(buf) - have);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            have += (size_t)n;
            if (have < kBlock * sizeof(int16_t))
                continue;

            float block[kBlock];
            for (int i = 0; i < kBlock; ++i)
                block[i] = (float)buf[i] / 32768.0f;
            analyzer.feed(block, kBlock);
            got_any = true;
            have = 0;
        }

        close(fd);
        if (pid > 0)
        {
            kill(pid, SIGTERM);
            waitpid(pid, nullptr, 0);
        }

        if (!got_any)
        {
            publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
    }

    publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
    g_finished.store(true, std::memory_order_release);
}

#else // CF_AUDIO_WASAPI

// ----------------------------------------------------------------------
// Loopback capture (Windows, WASAPI)
//
// The default render endpoint is opened in shared mode with
// AUDCLNT_STREAMFLAGS_LOOPBACK, so we receive exactly what the machine is
// playing (mpv included) without touching the player pipeline. The device
// mix format is usually float32 stereo at 48 kHz; it is downmixed to mono
// and averaged down to 8 kHz before the shared analyser sees it.
// ----------------------------------------------------------------------

// MinGW does not ship ksguid.lib, so spell the two WAVEFORMATEXTENSIBLE
// subformat GUIDs out instead of referencing KSDATAFORMAT_SUBTYPE_*.
const GUID kSubtypePcm =
    {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypeFloat =
    {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

bool format_supported(const WAVEFORMATEX *fmt)
{
    if (!fmt || fmt->nChannels == 0)
        return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        return fmt->wBitsPerSample == 32;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt);
        if (IsEqualGUID(ext->SubFormat, kSubtypeFloat))
            return fmt->wBitsPerSample == 32;
        if (IsEqualGUID(ext->SubFormat, kSubtypePcm))
            return fmt->wBitsPerSample == 16 || fmt->wBitsPerSample == 24 ||
                   fmt->wBitsPerSample == 32;
        return false;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_PCM)
        return fmt->wBitsPerSample == 16 || fmt->wBitsPerSample == 24 ||
               fmt->wBitsPerSample == 32;
    return false;
}

float sample_at(const BYTE *frame, int channel, int bits, bool is_float)
{
    const BYTE *p = frame + (size_t)channel * (size_t)(bits / 8);
    if (is_float)
    {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    if (bits == 16)
    {
        int16_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return (float)v / 32768.0f;
    }
    if (bits == 24)
    {
        int32_t v = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)p[2] << 16);
        if (v & 0x800000)
            v |= ~0xFFFFFF;
        return (float)v / 8388608.0f;
    }
    if (bits == 32)
    {
        int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return (float)((double)v / 2147483648.0);
    }
    return 0.0f;
}

void worker_wasapi()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Analyzer analyzer;
    std::vector<float> block;
    block.reserve(kBlock);

    while (g_running.load(std::memory_order_relaxed))
    {
        IMMDeviceEnumerator *enumerator = nullptr;
        IMMDevice *device = nullptr;
        IAudioClient *client = nullptr;
        IAudioCaptureClient *capture = nullptr;
        WAVEFORMATEX *format = nullptr;
        bool started = false;

        auto reset = [&]() {
            if (client && started)
                client->Stop();
            if (capture)
                capture->Release();
            if (client)
                client->Release();
            if (device)
                device->Release();
            if (enumerator)
                enumerator->Release();
            if (format)
                CoTaskMemFree(format);
            enumerator = nullptr;
            device = nullptr;
            client = nullptr;
            capture = nullptr;
            format = nullptr;
            started = false;
        };

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                      CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void **>(&enumerator));
        if (FAILED(hr) ||
            FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void **>(&client))) ||
            FAILED(client->GetMixFormat(&format)) ||
            !format_supported(format))
        {
            reset();
            publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            continue;
        }

        // 40 ms shared-mode buffer; the loop drains it every 10 ms. Event
        // callbacks are avoided because they behave differently for loopback
        // streams across Windows versions.
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK, 400000, 0, format,
                                nullptr);
        if (SUCCEEDED(hr))
            hr = client->GetService(__uuidof(IAudioCaptureClient),
                                    reinterpret_cast<void **>(&capture));
        if (SUCCEEDED(hr))
        {
            hr = client->Start();
            started = SUCCEEDED(hr);
        }
        if (FAILED(hr))
        {
            reset();
            publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            continue;
        }

        const int channels = format->nChannels;
        const int bits = format->wBitsPerSample;
        const bool is_float = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format)->SubFormat,
                         kSubtypeFloat));
        const UINT32 align = format->nBlockAlign;
        const double step = (double)format->nSamplesPerSec / (double)kRate;

        double acc = 0.0;
        int acc_n = 0;
        double need = step;
        auto last_sound = std::chrono::steady_clock::now();

        while (g_running.load(std::memory_order_relaxed))
        {
            UINT32 packet = 0;
            hr = capture->GetNextPacketSize(&packet);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
                break;
            if (FAILED(hr))
                break;

            if (packet == 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (std::chrono::steady_clock::now() - last_sound >
                    std::chrono::milliseconds(1000))
                    publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
                continue;
            }

            bool invalidated = false;
            while (packet > 0 && g_running.load(std::memory_order_relaxed))
            {
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
                {
                    invalidated = true;
                    break;
                }
                if (FAILED(hr))
                {
                    invalidated = true;
                    break;
                }

                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                if (!silent && data)
                {
                    for (UINT32 f = 0; f < frames; ++f)
                    {
                        const BYTE *frame = data + (size_t)f * align;
                        float mono = 0.0f;
                        for (int c = 0; c < channels; ++c)
                            mono += sample_at(frame, c, bits, is_float);
                        mono /= (float)channels;

                        acc += mono;
                        ++acc_n;
                        need -= 1.0;
                        while (need <= 0.0)
                        {
                            const float out = acc_n > 0
                                                  ? (float)(acc / (double)acc_n)
                                                  : 0.0f;
                            acc = 0.0;
                            acc_n = 0;
                            need += step;
                            block.push_back(out);
                            if ((int)block.size() == kBlock)
                            {
                                const float inst = analyzer.feed(block.data(), kBlock);
                                block.clear();
                                if (inst > 0.02f)
                                    last_sound = std::chrono::steady_clock::now();
                            }
                        }
                    }
                }
                capture->ReleaseBuffer(frames);
                if (FAILED(capture->GetNextPacketSize(&packet)))
                {
                    invalidated = true;
                    break;
                }
            }

            if (invalidated)
                break;

            if (std::chrono::steady_clock::now() - last_sound >
                std::chrono::milliseconds(1000))
                publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
        }

        reset();
        block.clear();
        acc = 0.0;
        acc_n = 0;
        need = step;
        // Device changed or the endpoint went away: reopen the new default.
        if (g_running.load(std::memory_order_relaxed))
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
    CoUninitialize();
    g_finished.store(true, std::memory_order_release);
}

#endif // CF_AUDIO_POSIX / CF_AUDIO_WASAPI

} // namespace

void ui_audio_start()
{
    if (g_running.exchange(true))
        return;
    g_finished.store(false, std::memory_order_release);
#if defined(CF_AUDIO_POSIX)
    g_thread = std::thread(worker_posix);
#else
    g_thread = std::thread(worker_wasapi);
#endif
    // Detached so an application exit while the takeover is open can never
    // trip std::terminate on a joinable thread; stop() still waits for it.
    g_thread.detach();
}

void ui_audio_stop()
{
    if (!g_running.exchange(false))
        return;
    for (int i = 0; i < 200 && !g_finished.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    publish(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
}

void ui_audio_set_volume(float vol01)
{
    g_volume.store(clamp01(vol01), std::memory_order_relaxed);
}

const AudioReactive &ui_audio_levels()
{
    static AudioReactive out;
    out.rms = g_shared.rms.load(std::memory_order_relaxed);
    out.bass = g_shared.bass.load(std::memory_order_relaxed);
    out.mid = g_shared.mid.load(std::memory_order_relaxed);
    out.treble = g_shared.treble.load(std::memory_order_relaxed);
    out.instrument = g_shared.instrument.load(std::memory_order_relaxed);
    out.density = g_shared.density.load(std::memory_order_relaxed);
    out.beat = g_shared.beat.load(std::memory_order_relaxed);
    out.pluck = g_shared.pluck.load(std::memory_order_relaxed);
    out.active = g_shared.active.load(std::memory_order_relaxed);
    return out;
}

#else // No capture backend on this platform

void ui_audio_start() {}
void ui_audio_stop() {}
void ui_audio_set_volume(float) {}

const AudioReactive &ui_audio_levels()
{
    static const AudioReactive idle;
    return idle;
}

#endif
