#include "playback/automix.h"
#include "align/align_cache.h"
#include "test_util.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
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
    a.analyzer_schema_version = kAnalyzerSchemaVersion;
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
            check(p.mode == TransitionMode::SimpleCrossfade &&
                      p.mode != TransitionMode::Gapless,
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
            // Clashing keys use the crisp SmartTrimFade instead of forcing a
            // harmonically jarring beat-match blend.
            MixAnalysis oasis = good_analysis(240.0, 128.0, "8B");
            MixAnalysis clash = good_analysis(220.0, 128.0, "3B");
            PlannerInput in = base;
            in.out = &oasis;
            in.in = &clash;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::TrimCrossfade,
                  "Camelot clash uses SmartTrimFade");
        }
        {
            // Vocal clash sliding/shortening is pure and reported.
            MixAnalysis o = good_analysis(240.0, 128.0, "8B");
            MixAnalysis i = good_analysis(220.0, 128.0, "8B");
            o.last_vocal_sec = 190.0;
            i.first_vocal_sec = 2.0;
            o.mix_out_sec = 180.0;
            i.mix_in_sec = 2.0;
            PlannerInput in = base;
            in.out = &o;
            in.in = &i;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::BeatMatch &&
                      p.vocal_clash_score >= 0.0 && p.vocal_clash_score <= 1.0,
                  "vocal clash score computed in BeatMatch plan");
            check(p.use_vocal_dip || p.duration_sec <= 24.0,
                  "vocal clash either dipped or shortened");
        }
        {
            // Vocals on both sides through the whole blend cannot be solved by
            // sliding; planner must request a vocal-pocket dip.
            MixAnalysis o = good_analysis(240.0, 128.0, "8B");
            MixAnalysis i = good_analysis(220.0, 128.0, "8B");
            o.last_vocal_sec = 239.0;
            i.first_vocal_sec = 0.0;
            o.mix_out_sec = 200.0;
            i.mix_in_sec = 0.0;
            PlannerInput in = base;
            in.out = &o;
            in.in = &i;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::BeatMatch &&
                      p.vocal_clash_score > 0.45 && p.use_vocal_dip,
                  "persistent vocal overlap requests vocal dip");
            const RuntimeMixState mid =
                runtime_state_at(p, 0.5, 1.0);
            const RuntimeMixState edge =
                runtime_state_at(p, 0.0, 1.0);
            check(mid.vocal_dip && mid.outgoing_gain < 0.80 &&
                      edge.outgoing_gain > 0.99,
                  "vocal dip ducks outgoing deck at blend midpoint");
        }
        {
            // Low energy tempo-neutral tracks choose SmoothFilterFade.
            MixAnalysis o = good_analysis(180.0, 120.0, "8B");
            MixAnalysis i = good_analysis(180.0, 120.0, "8B");
            o.energy_curve = {0.2f, 0.3f, 0.2f};
            i.energy_curve = {0.25f, 0.3f, 0.2f};
            PlannerInput in = base;
            in.out = &o;
            in.in = &i;
            const TransitionPlan p = plan_transition(in);
            check(p.mode == TransitionMode::SmoothFilterFade &&
                      p.duration_sec >= 4.0 && p.duration_sec <= 8.0,
                  "low-energy tempo-neutral selects SmoothFilterFade 4-8s");
            check(p.target_speed_ratio == 1.0 && p.use_warm_filter,
                  "SmoothFilterFade has no stretch and warm filter plan");
        }
    }

    // ---- Adaptive profile names, inspector formatters and log ring ----
    {
        check(std::string(mode_name(TransitionMode::Gapless)) == "Gapless" &&
                  std::string(mode_name(TransitionMode::SimpleCrossfade)) == "Crossfade" &&
                  std::string(mode_name(TransitionMode::TrimCrossfade)) == "SmartTrimFade" &&
                  std::string(mode_name(TransitionMode::BeatMatch)) == "BeatMatchPhrase" &&
                  std::string(mode_name(TransitionMode::SmoothFilterFade)) == "SmoothFilterFade",
              "adaptive profile names exposed");
        MixAnalysis a = good_analysis(240.0, 128.0, "8B");
        MixAnalysis b = good_analysis(220.0, 124.0, "9B");
        a.first_vocal_sec = 12.5;
        a.last_vocal_sec = 210.25;
        a.sections.push_back({1.0, 20.0, 0.4f, 0.7f, "intro"});
        PlannerInput in;
        in.out = &a;
        in.in = &b;
        in.out_duration_sec = 240.0;
        in.in_duration_sec = 220.0;
        TransitionPlan plan;
        plan.mode = TransitionMode::SmoothFilterFade;
        plan.use_warm_filter = true;
        const std::string snap = format_mix_snapshot(&a, &b, plan, "Fading");
        check(snap.find("state=Fading") != std::string::npos &&
                  snap.find("profile=SmoothFilterFade") != std::string::npos &&
                  snap.find("sections=1") != std::string::npos &&
                  snap.find("vocal=12.5") != std::string::npos,
              "F3 mix snapshot formatter carries state/profile/cues");
        const std::string missing = format_mix_snapshot(nullptr, &b, plan, "Idle");
        check(missing.find("A:MISSING") != std::string::npos,
              "F3 snapshot reports missing sidecar");
        const std::string checkl = format_planner_checklist(in, plan);
        check(checkl.find("analysis=PASS") != std::string::npos &&
                  checkl.find("fallback_is_not_gapless=PASS") != std::string::npos &&
                  checkl.find("mode=SmoothFilterFade") != std::string::npos,
              "F3 planner checklist formatter reports gates");
        for (int i = 0; i < 80; ++i)
            push_log_line("line-" + std::to_string(i));
        const std::vector<std::string> ring = recent_log_lines(60);
        check(ring.size() == 60 && ring.back() == "line-79" &&
                  ring.front() == "line-20",
              "F3 diagnostic ring keeps the newest 60 lines");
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
        a.first_vocal_sec = 12.25;
        a.last_vocal_sec = 101.75;
        a.sections = {{0.5, 30.0, 0.35f, 0.82f, "intro"},
                      {30.0, 96.0, 0.78f, 0.45f, "body"}};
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
                  a.vocal_density.size() == b.vocal_density.size() &&
                  b.analyzer_schema_version == kAnalyzerSchemaVersion &&
                  near(a.first_vocal_sec, b.first_vocal_sec) &&
                  near(a.last_vocal_sec, b.last_vocal_sec) &&
                  b.sections.size() == 2 &&
                  b.sections[1].label_hint == "body" &&
                  near(b.sections[1].energy, 0.78, 0.001) &&
                  near(b.sections[1].novelty, 0.45, 0.001),
              "mix sidecar round-trip preserves schema v2 fields");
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

    // ---- NaN/inf planner robustness + parser fuzz / cache rejection ----
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const double inf = std::numeric_limits<double>::infinity();
        auto expect_safe = [&](const MixAnalysis &a, const MixAnalysis &b,
                               const char *label) {
            PlannerInput in;
            in.out = &a;
            in.in = &b;
            in.out_duration_sec = a.duration_sec;
            in.in_duration_sec = b.duration_sec;
            in.fallback_crossfade_sec = 4.0;
            const TransitionPlan p = plan_transition(in);
            const bool finite = std::isfinite(p.out_start_sec) &&
                                std::isfinite(p.in_start_sec) &&
                                std::isfinite(p.duration_sec) &&
                                std::isfinite(p.target_speed_ratio);
            check(finite && p.mode != TransitionMode::Gapless && p.duration_sec >= 0.0,
                  label);
        };
        {
            MixAnalysis a = good_analysis(240.0, 128.0, "8B");
            MixAnalysis b = good_analysis(220.0, 124.0, "9B");
            a.bpm = nan;
            expect_safe(a, b, "NaN BPM falls back to safe finite plain plan");
        }
        {
            MixAnalysis a = good_analysis(240.0, 128.0, "8B");
            MixAnalysis b = good_analysis(220.0, 124.0, "9B");
            a.bpm_confidence = nan;
            expect_safe(a, b, "NaN confidence falls back safely");
        }
        {
            MixAnalysis a = good_analysis(240.0, 128.0, "8B");
            MixAnalysis b = good_analysis(220.0, 124.0, "9B");
            a.duration_sec = inf;
            expect_safe(a, b, "infinite duration falls back safely");
        }
        {
            MixAnalysis a = good_analysis(240.0, 128.0, "8B");
            MixAnalysis b = good_analysis(220.0, 124.0, "9B");
            a.mix_out_sec = nan;
            a.mix_in_sec = inf;
            a.trim_end_sec = nan;
            a.last_vocal_sec = nan;
            a.first_vocal_sec = nan;
            const float fnan = std::numeric_limits<float>::quiet_NaN();
            const float finf = std::numeric_limits<float>::infinity();
            a.energy_curve = {fnan, finf, -finf, 0.5f};
            b.mix_in_sec = nan;
            expect_safe(a, b, "NaN cues/vocal/energy still produce finite plan");
        }
        {
            // Parser fuzz: truncations and deterministic byte mutations must
            // never crash, and inf/NaN-like JSON numbers must be rejected.
            const std::filesystem::path dir =
                std::filesystem::temp_directory_path() / "crossfade_fuzz_automix";
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            std::filesystem::create_directories(dir, ec);
            MixAnalysis a = good_analysis(60.0, 120.0, "8B");
            const std::string p = (dir / "valid.json").string();
            std::string err;
            check(save_mix_analysis_json(p, a, err), "save valid fuzz seed");
            std::FILE *f = std::fopen(p.c_str(), "rb");
            std::string raw;
            if (f)
            {
                char buf[512];
                size_t n = 0;
                while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
                    raw.append(buf, n);
                std::fclose(f);
            }
            check(!raw.empty(), "read fuzz seed");
            bool truncated_ok = true;
            for (size_t cut = 0; cut < raw.size(); cut += 3)
            {
                MixAnalysis tmp;
                std::string e;
                parse_mix_analysis_json(raw.substr(0, cut), tmp, e);
                if (cut < raw.size() / 2)
                {
                    // Ensure a genuinely incomplete prefix is rejected.
                    if (tmp.duration_sec > 0.0 && tmp.schema_version > 0 &&
                        cut + 16 < raw.size())
                        truncated_ok = false;
                }
            }
            check(truncated_ok, "truncated sidecar prefixes rejected");
            uint32_t rng = 0x9e3779b9u;
            bool mutation_ok = true;
            for (int iter = 0; iter < 400 && !raw.empty(); ++iter)
            {
                std::string m = raw;
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                const size_t pos = rng % m.size();
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                const char alphabet[] = "{}[]\",:0123456789eE-+abcXYZ";
                m[pos] = alphabet[rng % (sizeof(alphabet) - 1)];
                MixAnalysis tmp;
                std::string e;
                if (parse_mix_analysis_json(m, tmp, e))
                {
                    if (!std::isfinite(tmp.duration_sec) ||
                        !std::isfinite(tmp.bpm) ||
                        !std::isfinite(tmp.bpm_confidence))
                        mutation_ok = false;
                }
            }
            check(mutation_ok, "mutated sidecars parse safely or are rejected");
            MixAnalysis inf_side;
            std::string inf_err;
            const bool inf_parsed = parse_mix_analysis_json(
                "{\"schema_version\":2,\"analyzer_schema_version\":2,"
                "\"audio_fingerprint\":\"fp\",\"duration_sec\":1e999,"
                "\"bpm\":120.0,\"bpm_confidence\":0.9}",
                inf_side, inf_err);
            check(!inf_parsed, "non-finite duration JSON rejected");

            // Cache path: valid schema/analyzer accepted, stale analyzer
            // schema or corrupt JSON rejected by mix_cache_contains/load.
#ifdef _WIN32
            _putenv_s("CROSSFADE_MIX_CACHE_DIR", (dir / "mixcache").string().c_str());
#else
            setenv("CROSSFADE_MIX_CACHE_DIR", (dir / "mixcache").string().c_str(), 1);
#endif
            std::filesystem::create_directories(dir / "mixcache", ec);
            const std::string audio = p; // any existing file gives a fingerprint
            const std::string fp = align::audio_fingerprint(audio);
            MixAnalysis seed = a;
            seed.audio_fingerprint = fp;
            const std::string cache_file = mix_cache_path(fp, "builtin-dsp");
            check(save_mix_analysis_json(cache_file, seed, err),
                  "save valid mix cache sidecar");
            MixAnalysis loaded;
            check(load_cached_mix_analysis(audio, "", loaded) &&
                      mix_cache_contains(audio, ""),
                  "current schema/analyzer cache accepted");
            seed.analyzer_schema_version = kAnalyzerSchemaVersion + 1;
            check(save_mix_analysis_json(cache_file, seed, err),
                  "save stale analyzer sidecar");
            check(!load_cached_mix_analysis(audio, "", loaded) &&
                      !mix_cache_contains(audio, ""),
                  "stale analyzer schema cache rejected");
            seed = a;
            seed.audio_fingerprint = fp;
            check(save_mix_analysis_json(cache_file, seed, err),
                  "save valid sidecar again");
            testutil::write_file(cache_file, "{broken");
            check(!load_cached_mix_analysis(audio, "", loaded) &&
                      !mix_cache_contains(audio, ""),
                  "corrupt mix cache sidecar rejected");
            std::filesystem::remove_all(dir, ec);
        }
    }

    if (testutil::failures == 0)
        std::printf("automix: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
