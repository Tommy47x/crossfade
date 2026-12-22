#include "playback/automix.h"
#include "test_util.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace automix;
using testutil::check;

static bool near(double a, double b, double eps = 0.02)
{
    return std::fabs(a - b) <= eps;
}

static MixAnalysis good_analysis(double dur, double bpm, const char *cam,
                                 double conf = 0.9)
{
    MixAnalysis a;
    a.schema_version = kSchemaVersion;
    a.audio_fingerprint = "fp";
    a.duration_sec = dur;
    a.bpm = bpm;
    a.bpm_confidence = conf;
    a.camelot = cam;
    a.key = "C major";
    a.trim_start_sec = 1.0;
    a.trim_end_sec = dur - 2.0;
    a.mix_in_sec = 2.0;
    a.mix_out_sec = dur - 20.0;
    a.beat_times = {2.0, 2.5, 3.0};
    a.downbeat_times = {2.0, 4.0, 6.0};
    return a;
}

int main()
{
    // ---- Half / double-time tempo ratio ----
    {
        const TempoMatch m1 = choose_tempo_ratio(87.0, 174.0, 6);
        check(near(m1.ratio, 1.0) && m1.within_threshold,
              "87 vs 174 BPM half/double pairing ratio 1.0");
        const TempoMatch m2 = choose_tempo_ratio(128.0, 132.0, 6);
        check(near(m2.ratio, 128.0 / 132.0, 0.002) && m2.within_threshold,
              "128 vs 132 BPM ~0.97 within +-6%");
        const TempoMatch m3 = choose_tempo_ratio(128.0, 132.0, 4);
        check(!m3.within_threshold || std::fabs(m3.ratio - 1.0) <= 0.04 + 1e-9,
              "4% threshold respected");
        const TempoMatch m4 = choose_tempo_ratio(90.0, 140.0, 6);
        check(!m4.within_threshold, "90 vs 140 BPM falls back (outside threshold)");
    }

    // ---- Camelot compatibility ----
    {
        check(near(camelot_compatibility("8A", "8A"), 1.0, 1e-6),
              "same Camelot key scores highest");
        check(camelot_compatibility("8A", "9A") > 0.6 &&
                  camelot_compatibility("8A", "9A") < 1.0,
              "adjacent Camelot key scores high");
        check(camelot_compatibility("8A", "8B") > 0.8,
              "relative major/minor boosts compatibility");
        check(camelot_compatibility("8A", "3B") < 0.3,
              "clashing Camelot keys score low");
    }

    // ---- TransitionPlanner guardrails ----
    {
        const MixAnalysis out_a = good_analysis(240.0, 128.0, "8B");
        const MixAnalysis in_a = good_analysis(220.0, 132.0, "9B");
        PlannerInput base;
        base.out = &out_a;
        base.in = &in_a;
        base.out_duration_sec = 240.0;
        base.in_duration_sec = 220.0;
        base.fallback_crossfade_sec = 5.0;
        base.max_tempo_shift_pct = 6;
        base.bass_swap_enabled = true;
        base.bass_swap_supported = true;

        {
            PlannerInput in = base;
            in.same_album_consecutive = true;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::Gapless &&
                      near(p.duration_sec, 0.0, 1e-6),
                  "consecutive album track forces Gapless");
        }
        {
            PlannerInput in = base;
            in.podcast = true;
            const TransitionPlan p = plan_transition(in);
            check(p.mode != TransitionMode::BeatMatch && p.mode != TransitionMode::Gapless,
                  "podcast falls back to SimpleCrossfade");
        }
        {
            PlannerInput in = base;
            in.long_mix = true;
            const TransitionPlan p = plan_transition(in);
            check(p.mode != TransitionMode::BeatMatch, "long mix does not beat-match");
        }
        {
            PlannerInput in = base;
            in.exclusive_audio = true;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::Gapless, "exclusive audio forces Gapless");
        }
        {
            PlannerInput in = base;
            in.low_power = true;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade,
                  "low power disables Smart AutoMix (SimpleCrossfade fallback)");
        }
        {
            MixAnalysis low = in_a;
            low.bpm_confidence = 0.2;
            PlannerInput in = base;
            in.in = &low;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade,
                  "low beat confidence falls back to plain Crossfade");
        }
        {
            PlannerInput in = base;
            in.out = nullptr;
            in.in = nullptr;
            in.fallback_crossfade_sec = 0.0;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade &&
                      near(p.duration_sec, 4.0, 1e-6),
                  "missing analysis with plain disabled falls back to 4.0 s Crossfade");
        }
        {
            PlannerInput in = base;
            in.out = nullptr;
            in.in = nullptr;
            in.fallback_crossfade_sec = 5.0;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade &&
                      near(p.duration_sec, 5.0, 1e-6),
                  "missing analysis uses configured plain Crossfade");
        }
        {
            PlannerInput in = base;
            in.out = nullptr;
            in.in = nullptr;
            in.low_power = true;
            in.fallback_crossfade_sec = 0.0;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade &&
                      near(p.duration_sec, 4.0, 1e-6),
                  "low power fallback is still animated Crossfade (never Gapless)");
        }
        {
            PlannerInput in = base;
            in.podcast = true;
            in.fallback_crossfade_sec = 0.0;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SimpleCrossfade &&
                      near(p.duration_sec, 4.0, 1e-6),
                  "podcast fallback is plain Crossfade, not Gapless");
        }
        {
            PlannerInput in = base;
            in.playback_speed = 1.25;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::TrimCrossfade &&
                      near(p.target_speed_ratio, 1.0, 1e-6),
                  "custom playback speed skips tempo shifting");
        }
        {
            PlannerInput in = base;
            in.fullscreen_video = true;
            const TransitionPlan p = plan_transition(in);
            check(near(p.target_speed_ratio, 1.0, 1e-6),
                  "fullscreen music video skips tempo shifting");
        }
        {
            PlannerInput in = base;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::BeatMatch && p.use_bass_swap &&
                      p.bar_count > 0 && p.duration_sec > 1.5 &&
                      p.target_speed_ratio > 0.9 && p.target_speed_ratio < 1.1,
                  "high-confidence beat match plans transition");
        }
        {
            // 87 vs 174 half/double-time must beat-match at ratio 1.0.
            MixAnalysis o = good_analysis(240.0, 87.0, "8B");
            MixAnalysis i = good_analysis(220.0, 174.0, "8B");
            PlannerInput in = base;
            in.out = &o;
            in.in = &i;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::BeatMatch &&
                      near(p.target_speed_ratio, 1.0),
                  "half/double-time tracks beat-match with ratio 1.0");
        }
        {
            // Clashing keys shorten the blend.
            MixAnalysis oasis = good_analysis(240.0, 128.0, "8B");
            MixAnalysis clash = good_analysis(220.0, 128.0, "3B");
            PlannerInput in = base;
            in.out = &oasis;
            in.in = &clash;
            const TransitionPlan p = plan_transition(in);
            const TransitionPlan good = plan_transition(base);
            check(p.mode == TransitionMode::BeatMatch &&
                      p.bar_count < good.bar_count,
                  "Camelot clash shortens the blend");
        }
    }

    // ---- Tempo ramp-back and abort/cancel reset ----
    {
        check(near(speed_at_progress(1.06, 1.0, 0.0), 1.06, 1e-6),
              "tempo ramp starts at target ratio");
        check(near(speed_at_progress(1.06, 1.0, 0.5), 1.06, 1e-6),
              "tempo ramp holds through first half of blend");
        check(near(speed_at_progress(1.06, 1.0, 1.0), 1.0, 1e-6),
              "tempo ramp returns to natural speed by end");
        const double mid = speed_at_progress(1.06, 1.0, 0.75);
        check(mid > 1.0 && mid < 1.06, "tempo ramp is monotonic across second half");
        const RuntimeMixState reset = reset_runtime_state(1.0);
        check(near(reset.incoming_speed, 1.0) && near(reset.outgoing_low_db, 0.0) &&
                  near(reset.incoming_low_db, 0.0) && !reset.bass_swap,
              "abort/cancel reset returns speed and EQ to neutral");
        TransitionPlan plan;
        plan.target_speed_ratio = 1.05;
        plan.use_bass_swap = true;
        const RuntimeMixState st = runtime_state_at(plan, 0.5, 1.0);
        check(st.bass_swap && st.outgoing_low_db < 0.0 && st.incoming_low_db < 0.0,
              "bass-swap midpoint attenuates low bands on both decks");
    }

    // ---- Sidecar JSON round-trip, atomic save, key invalidation ----
    {
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path() / "crossfade_test_automix";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        MixAnalysis a;
        a.schema_version = kSchemaVersion;
        a.audio_fingerprint = "12345:999";
        a.duration_sec = 123.45;
        a.bpm = 128.5;
        a.bpm_confidence = 0.87;
        a.beat_times = {1.0, 1.45, 1.9};
        a.downbeat_times = {1.0, 3.05};
        a.key = "F# minor";
        a.camelot = "11A";
        a.key_source = "builtin-chroma";
        a.beat_source = "builtin-dsp";
        a.trim_start_sec = 0.5;
        a.trim_end_sec = 121.0;
        a.energy_curve = {0.1f, 0.7f, 1.0f, 0.4f};
        a.vocal_density = {0.0f, 0.5f, 0.9f};
        a.mix_out_sec = 96.0;
        a.mix_in_sec = 2.0;
        const std::string path = (dir / "sidecar.json").string();
        std::string err;
        check(save_mix_analysis_json(path, a, err), "save mix sidecar");
        const std::string raw = [&]() {
            std::FILE *f = std::fopen(path.c_str(), "rb");
            std::string s;
            if (f)
            {
                char buf[512];
                size_t n = 0;
                while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
                    s.append(buf, n);
                std::fclose(f);
            }
            return s;
        }();
        MixAnalysis b;
        check(parse_mix_analysis_json(raw, b, err), "parse mix sidecar");
        check(near(a.bpm, b.bpm) && near(a.duration_sec, b.duration_sec) &&
                  a.camelot == b.camelot && a.key == b.key &&
                  near(a.mix_out_sec, b.mix_out_sec) &&
                  near(a.mix_in_sec, b.mix_in_sec) &&
                  a.beat_times.size() == b.beat_times.size() &&
                  a.energy_curve.size() == b.energy_curve.size() &&
                  a.vocal_density.size() == b.vocal_density.size(),
              "mix sidecar round-trip preserves fields");
        const std::string k1 = mix_cache_key("fp", kSchemaVersion, "builtin-dsp");
        const std::string k2 = mix_cache_key("fp", kSchemaVersion + 1, "builtin-dsp");
        const std::string k3 = mix_cache_key("fp", kSchemaVersion, "beat-model:123");
        check(k1 != k2, "mix cache key invalidates on schema bump");
        check(k1 != k3, "mix cache key invalidates on beat model change");

        // Stale/corrupt sidecar must be rejected rather than treated as valid.
        {
            MixAnalysis stale = a;
            stale.schema_version = kSchemaVersion + 1;
            const std::string p2 = (dir / "stale.json").string();
            check(save_mix_analysis_json(p2, stale, err), "save stale sidecar");
            std::string raw;
            {
                std::FILE *f = std::fopen(p2.c_str(), "rb");
                if (f)
                {
                    char buf[512];
                    size_t n = 0;
                    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
                        raw.append(buf, n);
                    std::fclose(f);
                }
            }
            MixAnalysis parsed;
            check(parse_mix_analysis_json(raw, parsed, err) &&
                      parsed.schema_version != kSchemaVersion,
                  "stale schema parsed but rejected by version check");
            testutil::write_file(p2, "{broken");
            check(!parse_mix_analysis_json("{\"schema_version\":1}", parsed, err),
                  "incomplete sidecar rejected");
        }
        std::filesystem::remove_all(dir, ec);
    }

    if (testutil::failures == 0)
        std::printf("automix: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
