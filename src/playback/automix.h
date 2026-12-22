#pragma once

// Local AutoMix: pure-C++ mix analysis, sidecar cache, and a pure transition
// planner shared by crossfade-align and the dual-mpv app.
//
// The planner and cache-key/JSON helpers have no mpv or UI dependencies so
// they can be unit-tested directly.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace automix
{

constexpr int kSchemaVersion = 2;
constexpr int kAnalyzerSchemaVersion = 2;
constexpr double kMaxAnalysisSeconds = 15.0 * 60.0;
// AutoMix must always fall back to a plain crossfade; even when the user has
// disabled the plain crossfade, missing/pending/stale analysis uses 4 s.
constexpr double kFallbackCrossfadeSec = 4.0;

struct MixSection
{
    double start_sec = 0.0;
    double end_sec = 0.0;
    float energy = 0.0f;
    float novelty = 0.0f;
    std::string label_hint; // intro | body | chorus | breakdown | outro
};

struct MixAnalysis
{
    int schema_version = kSchemaVersion;
    int analyzer_schema_version = kAnalyzerSchemaVersion;
    std::string audio_fingerprint;
    double duration_sec = 0.0;

    double bpm = 0.0;
    double bpm_confidence = 0.0;
    std::vector<double> beat_times;
    std::vector<double> downbeat_times;

    std::string key;
    std::string camelot;
    std::string key_source = "builtin-chroma";
    std::string beat_source = "builtin-dsp";

    double trim_start_sec = 0.0;
    double trim_end_sec = 0.0;
    std::vector<float> energy_curve;  // ~0.5 s bins, 0..1
    std::vector<float> vocal_density; // coarse per-second RMS, only if stem cached
    double first_vocal_sec = -1.0;
    double last_vocal_sec = -1.0;
    std::vector<MixSection> sections;

    double mix_out_sec = 0.0;
    double mix_in_sec = 0.0;
};

struct AnalyzeOptions
{
    std::string audio_path;
    std::string out_path;
    std::string beat_model;
    std::string beat_backend = "auto"; // auto | dsp | beat-this | onnx
    std::string key_model;             // optional ONNX key detector slot
    std::string ep = "auto";
    int threads = 0;
    int device_id = 0;
    bool require_gpu = false;
    bool force = false;
};

using AnalyzeProgress = std::function<void(const std::string &stage, int percent)>;

// Decode audio, run the built-in DSP analyzer (or optional Beat This! ONNX),
// write the cached sidecar and optional --out copy.
bool analyze_audio(const AnalyzeOptions &options, MixAnalysis &out,
                   const AnalyzeProgress &progress, std::string &error);

bool save_mix_analysis_json(const std::string &path, const MixAnalysis &analysis,
                            std::string &error);
bool parse_mix_analysis_json(const std::string &json, MixAnalysis &out,
                             std::string &error);

std::string mix_cache_dir();
std::string default_beat_model_path();
std::string beat_model_id_for(const std::string &beat_model);
std::string mix_cache_key(const std::string &audio_fp, int schema_version,
                          const std::string &beat_model_id);
std::string mix_cache_path(const std::string &audio_fp, const std::string &beat_model_id);

bool load_cached_mix_analysis(const std::string &audio_path,
                              const std::string &beat_model_path, MixAnalysis &out);
bool mix_cache_contains(const std::string &audio_path,
                        const std::string &beat_model_path);

struct CacheStats
{
    int count = 0;
    uint64_t bytes = 0;
};
CacheStats mix_cache_stats();
void clear_mix_cache();

struct PlannerInput
{
    const MixAnalysis *out = nullptr;
    const MixAnalysis *in = nullptr;
    double out_duration_sec = 0.0;
    double in_duration_sec = 0.0;

    bool respect_album_order = true;
    bool same_album_consecutive = false;
    bool podcast = false;
    bool long_mix = false;
    bool exclusive_audio = false;
    bool fullscreen_video = false;
    bool low_power = false;
    bool trim_silence = true;
    bool bass_swap_enabled = true;
    bool bass_swap_supported = true;
    double playback_speed = 1.0;
    double fallback_crossfade_sec = 5.0;
    int max_tempo_shift_pct = 6;
    int transition_length = 0; // 0 Auto, 1 Short, 2 Medium, 3 Long
    bool enable_stem_bridge = false; // opt-in, default off (soak-gated)
};

enum class TransitionMode
{
    Gapless,
    SimpleCrossfade,
    TrimCrossfade,
    BeatMatch,
    // Apple-Music-style profile names. The first two are compatibility
    // aliases for the existing enumerated transitions.
    SmartTrimFade = TrimCrossfade,
    BeatMatchPhrase = BeatMatch,
    SmoothFilterFade,
};

const char *mode_name(TransitionMode mode);

struct TransitionPlan
{
    TransitionMode mode = TransitionMode::SimpleCrossfade;
    double out_start_sec = 0.0;
    double in_start_sec = 0.0;
    double duration_sec = 0.0;
    double target_speed_ratio = 1.0;
    int bar_count = 0;
    bool use_bass_swap = false;
    bool use_vocal_dip = false;
    bool use_warm_filter = false;
    bool use_stem_bridge = false;
    double vocal_clash_score = 0.0;
    double compatibility_score = 0.0;
    std::string reason;
};

struct TempoMatch
{
    double ratio = 1.0;
    bool within_threshold = false;
    int out_multiple = 1; // 1, 2, or 0 (half)
};

TempoMatch choose_tempo_ratio(double out_bpm, double in_bpm, int max_shift_pct);
double camelot_compatibility(const std::string &a, const std::string &b);
TransitionPlan plan_transition(const PlannerInput &input);

// Last planner decision for the Settings -> AI Features status line. Safe to
// call from the UI thread; updated by the player when a plan is chosen.
void set_last_decision_line(const std::string &line);
std::string last_decision_line();

// Thread-safe 60-line diagnostic ring used by F3 AutoMix Inspector.
void push_log_line(const std::string &line);
std::vector<std::string> recent_log_lines(int max_lines = 60);

// Pure debug/snapshot formatters used by the F3/F4 overlays and unit tests.
std::string format_mix_snapshot(const MixAnalysis *a, const MixAnalysis *b,
                                const TransitionPlan &plan, const char *state);
std::string format_planner_checklist(const PlannerInput &in,
                                     const TransitionPlan &plan);

// Tempo ramp-back and runtime state (pure, unit-tested).
double speed_at_progress(double target_ratio, double user_speed, double progress,
                         double ramp_start = 0.5);
struct RuntimeMixState
{
    double incoming_speed = 1.0;
    double outgoing_low_db = 0.0;
    double incoming_low_db = 0.0;
    double outgoing_gain = 1.0; // vocal-pocket duck on the outgoing deck
    double incoming_gain = 1.0;
    bool bass_swap = false;
    bool vocal_dip = false;
    bool warm_filter = false;
};
RuntimeMixState runtime_state_at(const TransitionPlan &plan, double progress,
                                 double user_speed);
RuntimeMixState reset_runtime_state(double user_speed = 1.0);

} // namespace automix
