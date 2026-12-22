// Headless dual-libmpv (ao=null) integration test.
//
// Exercises the real MpvPlayer wrapper with two decks and local WAV fixtures:
//   a) Plain Crossfade: deadline trigger at duration - cf, standby at 0.0 s /
//      1.0x with a clean filter chain, gain ramp, EOF swap, single trigger,
//      and no AutoMix cache/planner work.
//   b) Smart AutoMix with missing analysis: planner falls back to a plain
//      Crossfade (never Gapless) and the real decks execute that fallback.
//   c) Smart AutoMix with valid 120 -> 124 BPM analysis: BeatMatch planner,
//      standby cueing via play_at + tempo speed, runtime speed ramp-back,
//      gain ramp and EOF swap.
//   d) Mid-blend abort: volumes/speeds/chain return to neutral, outgoing deck
//      keeps playing, standby stops, no swap.

#include "playback/automix.h"
#include "playback/crossfade.h"
#include "playback/mpvplayer.h"
#include "test_util.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#endif

using testutil::check;

namespace
{
constexpr double kPi = 3.14159265358979323846;

void put_u16(std::vector<unsigned char> &b, uint16_t v)
{
    b.push_back((unsigned char)(v & 0xff));
    b.push_back((unsigned char)((v >> 8) & 0xff));
}

void put_u32(std::vector<unsigned char> &b, uint32_t v)
{
    b.push_back((unsigned char)(v & 0xff));
    b.push_back((unsigned char)((v >> 8) & 0xff));
    b.push_back((unsigned char)((v >> 16) & 0xff));
    b.push_back((unsigned char)((v >> 24) & 0xff));
}

bool write_wav(const std::filesystem::path &path, double dur_sec, double bpm,
               double tone_hz)
{
    constexpr int sr = 44100;
    const int n = (int)std::lround(dur_sec * sr);
    std::vector<unsigned char> data;
    data.reserve((size_t)n * 2);
    const double period = bpm > 0.0 ? 60.0 / bpm : 0.0;
    for (int i = 0; i < n; ++i)
    {
        const double t = (double)i / (double)sr;
        double s = 0.25 * std::sin(2.0 * kPi * tone_hz * t) +
                   0.10 * std::sin(2.0 * kPi * tone_hz * 0.5 * t);
        if (period > 0.0)
        {
            const double ph = std::fmod(t, period);
            const double env = std::exp(-ph * 18.0);
            if (ph < 0.25)
                s += 0.85 * env * std::sin(2.0 * kPi * 85.0 * t) +
                     0.15 * env * std::sin(2.0 * kPi * 440.0 * t);
            s += 0.10 * std::sin(2.0 * kPi * 220.0 * t) +
                 0.05 * std::sin(2.0 * kPi * 330.0 * t);
        }
        s = std::max(-1.0, std::min(1.0, s));
        put_u16(data, (uint16_t)(int16_t)std::lround(s * 30000.0));
    }
    std::vector<unsigned char> wav;
    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    put_u32(wav, (uint32_t)(36 + data.size()));
    wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
    wav.insert(wav.end(), {'f', 'm', 't', ' '});
    put_u32(wav, 16);
    put_u16(wav, 1);
    put_u16(wav, 1);
    put_u32(wav, sr);
    put_u32(wav, sr * 2);
    put_u16(wav, 2);
    put_u16(wav, 16);
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    put_u32(wav, (uint32_t)data.size());
    wav.insert(wav.end(), data.begin(), data.end());
    std::ofstream out(path, std::ios::binary);
    if (!out)
        return false;
    out.write((const char *)wav.data(), (std::streamsize)wav.size());
    return (bool)out;
}

struct DualDeck
{
    std::unique_ptr<MpvPlayer> main;
    std::unique_ptr<MpvPlayer> standby;
    bool main_start_evt = false;
    bool main_end_evt = false;
    bool main_error = false;
    bool standby_start_evt = false;
    bool standby_error = false;
    bool standby_stop_evt = false;
    std::string last_error;
    int standby_starts = 0;

    DualDeck()
        : main(new MpvPlayer("firefox", "null")),
          standby(new MpvPlayer("firefox", "null"))
    {
        bind_callbacks();
    }

    ~DualDeck()
    {
        if (main)
            main->stop();
        if (standby)
            standby->stop();
    }

    void bind_callbacks()
    {
        main->set_event_callback([this](const std::string &e) {
            if (e == "start")
                main_start_evt = true;
            else if (e == "end")
                main_end_evt = true;
            else if (e.rfind("error", 0) == 0)
            {
                main_error = true;
                last_error = "main: " + e;
            }
        });
        standby->set_event_callback([this](const std::string &e) {
            if (e == "start")
            {
                standby_start_evt = true;
                ++standby_starts;
            }
            else if (e == "stop")
                standby_stop_evt = true;
            else if (e.rfind("error", 0) == 0)
            {
                standby_error = true;
                last_error = "standby: " + e;
            }
        });
    }

    void pump(int ms = 10)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        main->process_events();
        standby->process_events();
    }

    template <typename Pred>
    bool wait_for(Pred pred, int timeout_ms = 4000)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            pump();
            if (pred())
                return true;
        }
        pump();
        return pred();
    }

    void swap_roles()
    {
        main.swap(standby);
        bind_callbacks();
        // The incoming deck is now audibly the main deck; mirror the app's
        // post-swap normalization (speed 1.0, user volume, clean chain).
        main->set_speed(1.0);
        standby->set_speed(1.0);
        main->set_af("");
        main->set_volume(100);
        standby->set_volume(0);
        standby->stop();
        main_start_evt = true;
        main_end_evt = false;
        main_error = false;
        standby_start_evt = false;
        standby_error = false;
        standby_stop_evt = false;
    }
};

double af_has_scaletempo(MpvPlayer &p)
{
    return p.get_property_string("af").find("scaletempo") != std::string::npos ? 1.0
                                                                               : 0.0;
}

bool run_simple_fade(const std::filesystem::path &wav_a,
                     const std::filesystem::path &wav_b, double cf)
{
    DualDeck d;
    const double user_volume = 100.0;
    check(d.main->set_speed(1.0), "plain main speed 1.0");
    check(d.main->set_af(""), "plain main clean chain");
    check(d.main->set_volume(user_volume), "plain main volume");
    check(d.main->play(wav_a.string()), "plain main play");
    check(d.wait_for([&]() {
        return d.main_start_evt && d.main->cached_duration() > 1.0;
    }),
          "plain main start + duration");
    const double dur = d.main->cached_duration();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(8);
    bool fading = false;
    bool active = false;
    bool swapped = false;
    int triggers = 0;
    double trigger_remaining = 0.0;
    std::chrono::steady_clock::time_point fade_start{};
    while (std::chrono::steady_clock::now() < deadline)
    {
        d.pump();
        if (!fading)
        {
            const double pos = d.main->cached_time_pos();
            crossfade::NaturalInputs in;
            in.crossfade_duration = cf;
            in.track_duration = dur;
            in.position = pos;
            in.playing = true;
            in.loading = false;
            in.already_fading = false;
            in.repeat_one = false;
            in.target_cached = true;
            if (crossfade::should_start_natural(in))
            {
                ++triggers;
                trigger_remaining = dur - pos;
                fade_start = std::chrono::steady_clock::now();
                fading = true;
                check(d.standby->set_speed(1.0), "plain standby speed 1.0");
                check(d.standby->set_af(""), "plain standby clean chain");
                check(d.standby->set_volume(0.0), "plain standby starts silent");
                check(d.standby->play(wav_b.string()), "plain standby play");
                check(d.wait_for([&]() { return d.standby_start_evt; }, 2000),
                      "plain standby start event");
                active = true;
                const double speed = d.standby->get_property_double("speed");
                check(std::fabs(speed - 1.0) < 1e-3, "plain standby speed is 1.0x");
                check(af_has_scaletempo(*d.standby) == 0.0,
                      "plain standby has no scaletempo");
                d.pump(20);
                const double spos = d.standby->get_property_double("time-pos");
                check(spos >= 0.0 && spos < 1.0, "plain standby starts near 0.0 s");
            }
            else if (d.main_end_evt)
            {
                check(false, "plain main ended before fade trigger");
                return false;
            }
        }
        else if (active)
        {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                              fade_start)
                    .count();
            const double t = std::min(elapsed / std::max(cf, 0.1), 1.0);
            const crossfade::Gains g = crossfade::gains(t);
            check(std::isfinite(g.incoming) && std::isfinite(g.outgoing),
                  "plain ramp gains finite");
            if (!d.standby->set_volume(g.incoming * user_volume))
                check(false, "plain standby ramp volume");
            if (!d.main->set_volume(g.outgoing * user_volume))
                check(false, "plain main ramp volume");
            if (d.main_end_evt)
            {
                d.swap_roles();
                swapped = true;
                break;
            }
        }
    }
    check(triggers == 1, "plain Crossfade triggers exactly once");
    check(trigger_remaining <= cf + 0.06 && trigger_remaining >= cf - 0.35,
          "plain Crossfade triggers at duration - crossfade_sec");
    check(fading && active && swapped, "plain Crossfade completed EOF swap");
    check(!d.main_error && !d.standby_error, "plain Crossfade has no mpv errors");
    if (swapped)
    {
        const double s = d.main->get_property_double("speed");
        const double v = d.main->get_property_double("volume");
        check(std::fabs(s - 1.0) < 1e-3, "plain incoming main speed 1.0 after swap");
        check(std::fabs(v - user_volume) < 0.5, "plain incoming main volume restored");
        check(af_has_scaletempo(*d.main) == 0.0, "plain incoming main chain clean");
    }
    return true;
}
} // namespace

int main()
{
    namespace fs = std::filesystem;
#ifdef _WIN32
    const long pid = _getpid();
#else
    const long pid = (long)getpid();
#endif
    const fs::path root =
        fs::temp_directory_path() / ("crossfade_dual_mpv_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "config", ec);
    fs::create_directories(root / "mix", ec);
    fs::create_directories(root / "align", ec);
    auto set_env = [](const char *name, const std::string &value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 1);
#endif
    };
    set_env("P100_CONFIG_DIR", (root / "config").string());
    set_env("CROSSFADE_MIX_CACHE_DIR", (root / "mix").string());
    set_env("CROSSFADE_ALIGN_CACHE_DIR", (root / "align").string());
#ifdef CROSSFADE_TEST_FFMPEG
    if (fs::is_regular_file(CROSSFADE_TEST_FFMPEG, ec))
        set_env("P100_FFMPEG", CROSSFADE_TEST_FFMPEG);
#endif

    const fs::path wav_a = root / "tone_a.wav";
    const fs::path wav_b = root / "tone_b.wav";
    check(write_wav(wav_a, 2.6, 0.0, 440.0), "write short WAV A");
    check(write_wav(wav_b, 2.6, 0.0, 660.0), "write short WAV B");

    // ---- a) Plain Crossfade without AutoMix / cache ----
    {
        // Settings defaults: plain Crossfade on (5 s default; test uses 0.6 s
        // for a quick fixture), AutoMix off. No planner/cache is consulted.
        Settings plain;
        plain.crossfade_enabled = true;
        plain.crossfade_sec = 0.6f;
        check(!plain.automix_enabled, "plain Crossfade leaves AutoMix off");
        check(automix::mix_cache_stats().count == 0,
              "plain Crossfade does not touch mix cache");
        run_simple_fade(wav_a, wav_b, plain.crossfade_sec);
        check(automix::mix_cache_stats().count == 0,
              "plain Crossfade left mix cache empty");
    }

    // ---- b) AutoMix missing analysis -> 4 s (clamped) plain fallback ----
    {
        automix::PlannerInput pin;
        pin.out = nullptr;
        pin.in = nullptr;
        pin.out_duration_sec = 2.6;
        pin.in_duration_sec = 2.6;
        pin.fallback_crossfade_sec = 0.0;
        const automix::TransitionPlan plan = automix::plan_transition(pin);
        check(plan.mode == automix::TransitionMode::SimpleCrossfade,
              "AutoMix missing analysis falls back to SimpleCrossfade");
        check(plan.mode != automix::TransitionMode::Gapless,
              "AutoMix missing analysis never hard-cuts");
        check(std::fabs(plan.duration_sec - 1.3) < 0.02,
              "fallback uses 4.0s default then caps to half track");
        run_simple_fade(wav_a, wav_b, plan.duration_sec);
    }

    // ---- c) AutoMix valid 120 -> 124 BPM BeatMatch ----
    {
        const fs::path wav_c1 = root / "pulse120.wav";
        const fs::path wav_c2 = root / "pulse124.wav";
        check(write_wav(wav_c1, 10.0, 120.0, 220.0), "write 120 BPM fixture");
        check(write_wav(wav_c2, 10.0, 124.0, 220.0), "write 124 BPM fixture");
        automix::MixAnalysis an1, an2;
        std::string err;
        automix::AnalyzeOptions o1;
        o1.audio_path = wav_c1.string();
        o1.out_path = (root / "pulse120.json").string();
        o1.force = true;
        automix::AnalyzeOptions o2;
        o2.audio_path = wav_c2.string();
        o2.out_path = (root / "pulse124.json").string();
        o2.force = true;
        const bool a1 = automix::analyze_audio(o1, an1, {}, err);
        if (!a1)
            std::fprintf(stderr, "dual_mpv analyze A failed: %s\n", err.c_str());
        const bool a2 = automix::analyze_audio(o2, an2, {}, err);
        if (!a2)
            std::fprintf(stderr, "dual_mpv analyze B failed: %s\n", err.c_str());
        check(a1 && a2, "AutoMix analyzer processes 120/124 BPM fixtures");
        if (a1 && a2)
        {
            automix::PlannerInput pin;
            pin.out = &an1;
            pin.in = &an2;
            pin.out_duration_sec = an1.duration_sec;
            pin.in_duration_sec = an2.duration_sec;
            pin.fallback_crossfade_sec = 4.0;
            pin.max_tempo_shift_pct = 6;
            pin.transition_length = 0;
            pin.bass_swap_enabled = true;
            pin.bass_swap_supported = false;
            pin.playback_speed = 1.0;
            const automix::TransitionPlan plan = automix::plan_transition(pin);
            check(plan.mode == automix::TransitionMode::BeatMatch,
                  "120 -> 124 BPM plans BeatMatch");
            check(std::fabs(plan.target_speed_ratio - (120.0 / 124.0)) < 0.03,
                  "BeatMatch speed ratio near 0.968");
            check(plan.duration_sec >= 1.5 &&
                      plan.out_start_sec + plan.duration_sec <=
                          an1.duration_sec + 0.05,
                  "BeatMatch cue/duration inside outgoing track");

            DualDeck d;
            check(d.main->set_speed(1.0) && d.main->set_af("") &&
                      d.main->set_volume(100.0),
                  "automix main setup");
            check(d.main->play(wav_c1.string()), "automix main play");
            check(d.wait_for([&]() {
                return d.main_start_evt && d.main->cached_duration() > 5.0;
            }),
                  "automix main start");
            const double dur = d.main->cached_duration();
            // Jump near the planning window so the test does not wait the
            // whole fixture; seek is asynchronous and position updates via
            // the same cached observer used by the real app.
            const double seek_to = std::max(0.0, plan.out_start_sec - 0.15);
            if (seek_to > 0.1)
            {
                d.main->seek(seek_to);
                check(d.wait_for(
                          [&]() {
                              return std::fabs(d.main->cached_time_pos() - seek_to) < 0.35;
                          },
                          3000),
                      "automix main seek for cue");
            }
            bool fading = false, active = false, swapped = false;
            int triggers = 0;
            double trigger_pos = 0.0;
            double initial_in_speed = 0.0;
            double mid_in_speed = 0.0;
            double end_in_speed = 0.0;
            bool mid_seen = false;
            std::chrono::steady_clock::time_point fade_start{};
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(9);
            while (std::chrono::steady_clock::now() < deadline)
            {
                d.pump();
                const double pos = d.main->cached_time_pos();
                if (!fading)
                {
                    if (pos >= plan.out_start_sec)
                    {
                        ++triggers;
                        trigger_pos = pos;
                        fade_start = std::chrono::steady_clock::now();
                        fading = true;
                        const double in_speed = plan.target_speed_ratio;
                        check(d.standby->set_speed(in_speed),
                              "automix standby initial speed");
                        check(d.standby->set_af("scaletempo"),
                              "automix BeatMatch applies scaletempo");
                        check(d.standby->set_volume(0.0),
                              "automix standby starts silent");
                        check(d.standby->play_at(wav_c2.string(), plan.in_start_sec),
                              "automix standby play_at cue");
                        check(d.wait_for([&]() { return d.standby_start_evt; }, 2500),
                              "automix standby start event");
                        active = true;
                        initial_in_speed = d.standby->get_property_double("speed");
                        check(std::fabs(initial_in_speed - in_speed) < 0.03,
                              "AutoMix standby starts at BeatMatch tempo ratio");
                        check(af_has_scaletempo(*d.standby) == 1.0,
                              "AutoMix standby holds scaletempo");
                        d.pump(20);
                        const double spos = d.standby->get_property_double("time-pos");
                        check(spos >= plan.in_start_sec - 0.1 &&
                                  spos <= plan.in_start_sec + 1.0,
                              "AutoMix standby starts at planned in_start cue");
                    }
                    else if (d.main_end_evt)
                    {
                        check(false, "AutoMix main ended before planned cue");
                        break;
                    }
                }
                else if (active)
                {
                    const double elapsed =
                        std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - fade_start)
                            .count();
                    const double t = std::min(elapsed / std::max(plan.duration_sec, 0.1), 1.0);
                    const automix::RuntimeMixState st =
                        automix::runtime_state_at(plan, t, 1.0);
                    d.standby->set_speed(st.incoming_speed);
                    d.main->set_speed(1.0);
                    const crossfade::Gains g = crossfade::gains(t);
                    d.standby->set_volume(g.incoming * 100.0);
                    d.main->set_volume(g.outgoing * 100.0);
                    if (t >= 0.55 && t <= 0.7 && !mid_seen)
                    {
                        mid_seen = true;
                        mid_in_speed = d.standby->get_property_double("speed");
                    }
                    if (t >= 0.95)
                        end_in_speed = d.standby->get_property_double("speed");
                    if (d.main_end_evt)
                    {
                        d.swap_roles();
                        swapped = true;
                        break;
                    }
                }
            }
            check(triggers == 1, "AutoMix triggers exactly once");
            check(fading && active && swapped, "AutoMix BeatMatch completes EOF swap");
            check(trigger_pos >= plan.out_start_sec - 0.12 &&
                      trigger_pos <= plan.out_start_sec + 1.0,
                  "AutoMix trigger lands at planned out_start cue");
            check(!d.main_error && !d.standby_error, "AutoMix has no mpv errors");
            check(std::fabs(initial_in_speed - plan.target_speed_ratio) < 0.03,
                  "AutoMix incoming tempo starts shifted");
            check(mid_seen &&
                      std::fabs(mid_in_speed - 1.0) <
                          std::fabs(plan.target_speed_ratio - 1.0),
                  "AutoMix tempo begins ramping back by mid/late blend");
            check(std::fabs(end_in_speed - 1.0) < 0.08,
                  "AutoMix tempo returns to 1.0x by end of blend");
            if (swapped)
            {
                check(std::fabs(d.main->get_property_double("speed") - 1.0) < 1e-3,
                      "AutoMix incoming main speed normalized after swap");
                check(std::fabs(d.main->get_property_double("volume") - 100.0) < 1.0,
                      "AutoMix incoming main volume restored after swap");
                check(af_has_scaletempo(*d.main) == 0.0,
                      "AutoMix post-swap chain cleaned");
            }
            (void)dur;
        }
    }

    // ---- d) Mid-blend abort returns to neutral, no swap ----
    {
        DualDeck d;
        check(d.main->set_speed(1.0) && d.main->set_af("") &&
                  d.main->set_volume(100.0),
              "abort main setup");
        check(d.main->play(wav_a.string()), "abort main play");
        check(d.wait_for([&]() {
            return d.main_start_evt && d.main->cached_duration() > 1.0;
        }),
              "abort main start");
        const double dur = d.main->cached_duration();
        const double cf = 1.0;
        bool triggered = false;
        while (!triggered)
        {
            d.pump();
            crossfade::NaturalInputs in;
            in.crossfade_duration = cf;
            in.track_duration = dur;
            in.position = d.main->cached_time_pos();
            in.playing = true;
            in.loading = false;
            in.already_fading = false;
            in.repeat_one = false;
            in.target_cached = true;
            if (crossfade::should_start_natural(in))
            {
                triggered = true;
                check(d.standby->set_speed(1.0), "abort standby speed");
                check(d.standby->set_af(""), "abort standby chain");
                check(d.standby->set_volume(0.0), "abort standby silent");
                check(d.standby->play(wav_b.string()), "abort standby play");
                check(d.wait_for([&]() { return d.standby_start_evt; }, 2000),
                      "abort standby start");
            }
            if (d.main_end_evt)
                break;
        }
        check(triggered, "abort fade triggered");
        // Advance a little into the blend, then simulate an interruption.
        for (int i = 0; i < 12; ++i)
        {
            d.pump(10);
            const double t = 0.15 / cf;
            const crossfade::Gains g = crossfade::gains(t);
            d.standby->set_volume(g.incoming * 100.0);
            d.main->set_volume(g.outgoing * 100.0);
        }
        MpvPlayer *original_main = d.main.get();
        d.main->set_volume(100.0);
        d.standby->set_volume(0.0);
        d.standby->stop();
        d.main->set_speed(1.0);
        d.standby->set_speed(1.0);
        d.standby->set_af("");
        const automix::RuntimeMixState reset = automix::reset_runtime_state(1.0);
        check(std::fabs(reset.incoming_speed - 1.0) < 1e-6 &&
                  std::fabs(reset.outgoing_low_db) < 1e-6 &&
                  std::fabs(reset.incoming_low_db) < 1e-6 && !reset.bass_swap,
              "abort reset state is neutral");
        for (int i = 0; i < 6; ++i)
            d.pump(10);
        check(d.main.get() == original_main, "mid-blend abort does not swap decks");
        check(!d.main_end_evt, "outgoing deck keeps playing after abort");
        check(std::fabs(d.main->get_property_double("speed") - 1.0) < 1e-3,
              "abort restores outgoing speed 1.0x");
        check(std::fabs(d.main->get_property_double("volume") - 100.0) < 0.5,
              "abort restores outgoing volume");
        check(d.standby_stop_evt || !d.standby->is_playing(),
              "abort stops standby deck");
        check(!d.standby_error && !d.main_error, "abort has no mpv errors");
    }

    fs::remove_all(root, ec);
    if (testutil::failures == 0)
        std::printf("dual_mpv: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
