#pragma once

// Monotonic visual-time clock and one-way highlight latches for the lyrics UI.
//
// mpv's reported `time-pos` can wobble backward around audio-buffer refills,
// frame hitches or stale property polls. Feeding that raw value to the lyric
// highlight / karaoke fill makes syllables jump back and forth. This module
// keeps the visual clock strictly non-decreasing during playback, resets it
// only on explicit epoch changes (seek / track / deck swap / dataset change),
// and provides a one-way ratchet for line/word/syllable/fill progress.

#include <cstdint>
#include <string>
#include <vector>

namespace lyrics_clock
{

struct State
{
    std::string track_id;
    std::uint64_t track_gen = 0;
    std::uint64_t seek_epoch = 0;
    double visual_time = 0.0;
    double last_raw = 0.0;
    double last_update_time = 0.0;
    bool initialized = false;
    bool playing = false;
    bool last_reset = true;
    int highest_active_line = -1;
    // Optional safety net for external seeks (MPRIS/SMTC) that bypass the app's
    // explicit epoch counter: track how long raw mpv time has stayed >1.5 s
    // behind the visual clock.
    bool behind_active = false;
    double behind_since = 0.0;
    double behind_raw = 0.0;
};

struct UpdateResult
{
    double visual_time = 0.0;
    bool reset = false;
    bool snapped_backward = false;
    bool safety_reset = false;
};

// Frame gate: repeated reads during the same rendered frame must return the
// same result and must never double-advance or revert the clock.
struct FrameGate
{
    bool valid = false;
    std::uint64_t frame_id = 0;
    UpdateResult last;
};

// Safety net: external seek detection threshold / consecutive duration.
constexpr double kSafetyBehindSec = 1.5;
constexpr double kSafetyConsecutiveSec = 0.300;

// Safe fill fraction for a timed span. Zero-duration or reversed spans never
// divide by zero / produce NaN: they are complete as soon as `t >= start`.
float span_fill(double start_sec, double end_sec, double t_sec);

// Clamp helper used by the clock and tests. Never resets backward on raw
// jitter or a single bogus poll: `hard_reset` is the only explicit jump.
double clamp_visual_time(double previous, double raw_time, bool playing,
                         double dt, bool hard_reset, bool &did_reset,
                         bool &snapped_backward);

// Advance the clock with explicit session keys. A changed track_gen or
// seek_epoch is an explicit reset. Safe to call on old call sites without
// keys through the compatibility wrapper below.
UpdateResult advance_epoch(State &state, const std::string &track_id,
                           std::uint64_t track_gen, std::uint64_t seek_epoch,
                           double raw_time, bool playing, double dt,
                           bool hard_reset, double now_time);

// Compatibility wrapper for older callers/tests: track_id changes bump an
// internal generation automatically.
UpdateResult advance(State &state, const std::string &track_id, double raw_time,
                     bool playing, double dt, bool hard_reset, double now_time);

// Once-per-frame guarded update.
UpdateResult advance_frame(State &state, FrameGate &gate, std::uint64_t frame_id,
                           const std::string &track_id,
                           std::uint64_t track_gen, std::uint64_t seek_epoch,
                           double raw_time, bool playing, double dt,
                           bool hard_reset, double now_time);

// Largest index with start_ms <= t_ms on a monotonic non-decreasing array.
// Returns -1 when no item has started yet.
int active_line_binary_search(const std::vector<int> &line_start_ms, int t_ms);

// One-way progress ratchet at every level (line, word, syllable, fill).
struct LyricProgress
{
    int line = -1;
    int word = -1;
    int syllable = -1;
    float fill = 0.0f;
};

struct SpanLatch
{
    std::uint64_t track_gen = 0;
    std::uint64_t seek_epoch = 0;
    bool initialized = false;
    int max_word = -1;
    int max_syllable = -1;
    float max_fill = 0.0f;

    void reset();
    void reset(std::uint64_t track_gen, std::uint64_t seek_epoch);
    LyricProgress update(std::uint64_t track_gen, std::uint64_t seek_epoch,
                         const LyricProgress &raw);
};

struct ProgressLatch
{
    std::uint64_t track_gen = 0;
    std::uint64_t seek_epoch = 0;
    bool initialized = false;
    int max_line = -1;
    int max_word = -1;
    int max_syllable = -1;
    float max_fill = 0.0f;

    void reset();
    void reset(std::uint64_t track_gen, std::uint64_t seek_epoch);
    LyricProgress update(std::uint64_t track_gen, std::uint64_t seek_epoch,
                         const LyricProgress &raw);
};

// Provider label resolution: active auto-synced lyrics always display
// "Crossfade"; reverting restores the preserved original provider. Header
// inline so lightweight parser-only targets do not need lyrics_clock.cpp.
inline std::string resolve_provider_label(bool auto_synced, bool reverted,
                                          const std::string &source,
                                          const std::string &source_provider)
{
    if (auto_synced && !reverted)
        return "Crossfade";
    if (reverted && !source_provider.empty())
        return source_provider;
    if (!source_provider.empty() && source == "Crossfade")
        return source_provider;
    if (!source.empty())
        return source;
    return source_provider;
}

// Strict monotonic sanitization for an already-populated line start list
// (used on cache load/parse).
void sanitize_line_starts(std::vector<int> &starts_ms);

} // namespace lyrics_clock
