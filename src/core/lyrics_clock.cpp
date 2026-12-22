#include "lyrics_clock.h"

#include <algorithm>
#include <cmath>

namespace lyrics_clock
{
namespace
{
float clamp_fill(float v)
{
    if (!std::isfinite(v))
        return 0.0f;
    return std::max(0.0f, std::min(1.0f, v));
}
} // namespace

float span_fill(double start_sec, double end_sec, double t_sec)
{
    if (!std::isfinite(start_sec) || !std::isfinite(end_sec) ||
        !std::isfinite(t_sec))
        return 0.0f;
    if (end_sec - start_sec <= 1e-4)
        return t_sec >= start_sec ? 1.0f : 0.0f;
    if (t_sec <= start_sec)
        return 0.0f;
    if (t_sec >= end_sec)
        return 1.0f;
    return (float)std::clamp((t_sec - start_sec) / (end_sec - start_sec), 0.0,
                             1.0);
}

double clamp_visual_time(double previous, double raw_time, bool playing,
                         double dt, bool hard_reset, bool &did_reset,
                         bool &snapped_backward)
{
    did_reset = false;
    snapped_backward = false;
    if (!std::isfinite(previous) || previous < 0.0)
        previous = 0.0;
    if (!std::isfinite(raw_time))
        raw_time = previous;
    raw_time = std::max(0.0, raw_time);
    if (!(dt > 0.0) || dt > 0.25)
        dt = 1.0 / 60.0;

    if (hard_reset)
    {
        did_reset = true;
        return raw_time;
    }

    if (!playing)
        return previous; // freeze cleanly while paused

    // Advance with the frame clock. mpv can be slightly ahead; catch up toward
    // it with a small bounded step instead of jumping, and never step
    // backward on a noisy / stale behind sample.
    const double step = std::min(dt, 0.10);
    double visual = previous + step;
    if (raw_time > visual)
    {
        const double gap = raw_time - visual;
        const double catchup =
            std::min(gap, std::min(0.05, gap * std::min(1.0, 8.0 * dt)));
        visual += catchup;
        if (visual > raw_time)
            visual = raw_time;
    }
    else if (visual - raw_time > 0.15)
    {
        // mpv is stalled behind the prediction; slow gently rather than
        // running away and later snapping back.
        visual = previous + step * 0.55;
    }
    return std::max(previous, visual);
}

int active_line_binary_search(const std::vector<int> &line_start_ms, int t_ms)
{
    if (line_start_ms.empty())
        return -1;
    // Largest index with start <= t_ms. Duplicate starts select the last
    // duplicate, matching monotonic timestamp sanitization.
    auto it = std::upper_bound(line_start_ms.begin(), line_start_ms.end(), t_ms);
    if (it == line_start_ms.begin())
        return -1;
    return (int)(it - line_start_ms.begin()) - 1;
}

UpdateResult advance_epoch(State &state, const std::string &track_id,
                           std::uint64_t track_gen, std::uint64_t seek_epoch,
                           double raw_time, bool playing, double dt,
                           bool hard_reset, double now_time)
{
    UpdateResult out;
    const bool key_changed =
        !state.initialized || state.track_id != track_id ||
        state.track_gen != track_gen || state.seek_epoch != seek_epoch;
    if (key_changed)
    {
        state = State{};
        state.track_id = track_id;
        state.track_gen = track_gen;
        state.seek_epoch = seek_epoch;
        state.initialized = true;
        hard_reset = true;
    }
    if (!std::isfinite(now_time))
        now_time = state.last_update_time;
    if (!std::isfinite(raw_time))
        raw_time = state.visual_time;
    raw_time = std::max(0.0, raw_time);
    if (state.last_update_time > 0.0 && now_time >= state.last_update_time)
    {
        const double elapsed = now_time - state.last_update_time;
        if (!(dt > 0.0) || dt > 0.25)
            dt = std::clamp(elapsed, 0.0, 0.1);
    }
    state.last_update_time = now_time;

    // Optional safety net for external seeks (MPRIS / SMTC) that bypass the
    // explicit epoch: only snap backward if raw stays strictly >1.5 s behind
    // the visual clock for at least 300 ms of consecutive samples.
    bool safety = false;
    if (!hard_reset)
    {
        if (raw_time < state.visual_time - kSafetyBehindSec)
        {
            if (!state.behind_active)
            {
                state.behind_active = true;
                state.behind_since = now_time;
                state.behind_raw = raw_time;
            }
            else if (now_time - state.behind_since >= kSafetyConsecutiveSec)
            {
                safety = true;
            }
        }
        else
        {
            state.behind_active = false;
        }
    }
    else
    {
        state.behind_active = false;
    }
    if (safety)
        hard_reset = true;

    bool did_reset = false;
    bool snapped_backward = false;
    const double next = clamp_visual_time(state.visual_time, raw_time, playing,
                                          dt, hard_reset, did_reset,
                                          snapped_backward);
    if (safety)
    {
        did_reset = true;
        snapped_backward = true;
    }
    out.visual_time = next;
    out.reset = did_reset;
    out.snapped_backward = snapped_backward;
    out.safety_reset = safety;
    state.visual_time = next;
    state.last_raw = raw_time;
    state.playing = playing;
    state.last_reset = did_reset;
    if (did_reset)
        state.highest_active_line = -1;
    return out;
}

UpdateResult advance(State &state, const std::string &track_id, double raw_time,
                     bool playing, double dt, bool hard_reset, double now_time)
{
    std::uint64_t gen = state.track_gen;
    if (!state.initialized || state.track_id != track_id)
        ++gen;
    return advance_epoch(state, track_id, gen, state.seek_epoch, raw_time,
                         playing, dt, hard_reset, now_time);
}

UpdateResult advance_frame(State &state, FrameGate &gate, std::uint64_t frame_id,
                           const std::string &track_id,
                           std::uint64_t track_gen, std::uint64_t seek_epoch,
                           double raw_time, bool playing, double dt,
                           bool hard_reset, double now_time)
{
    if (gate.valid && gate.frame_id == frame_id)
        return gate.last;
    gate.valid = true;
    gate.frame_id = frame_id;
    gate.last = advance_epoch(state, track_id, track_gen, seek_epoch, raw_time,
                              playing, dt, hard_reset, now_time);
    return gate.last;
}

void SpanLatch::reset()
{
    initialized = false;
    track_gen = 0;
    seek_epoch = 0;
    max_word = -1;
    max_syllable = -1;
    max_fill = 0.0f;
}

void SpanLatch::reset(std::uint64_t gen, std::uint64_t epoch)
{
    reset();
    track_gen = gen;
    seek_epoch = epoch;
    initialized = true;
}

LyricProgress SpanLatch::update(std::uint64_t gen, std::uint64_t epoch,
                                const LyricProgress &raw)
{
    if (!initialized || track_gen != gen || seek_epoch != epoch)
        reset(gen, epoch);
    const float fill = clamp_fill(raw.fill);
    if (raw.word < max_word)
        return {0, max_word, max_syllable, max_fill};
    if (raw.word > max_word)
    {
        max_word = raw.word;
        max_syllable = raw.syllable;
        max_fill = fill;
        return {0, max_word, max_syllable, max_fill};
    }
    // Same word: syllables ratchet forward, resetting fill on a new syllable.
    if (raw.syllable < max_syllable)
        return {0, max_word, max_syllable, max_fill};
    if (raw.syllable > max_syllable)
    {
        max_syllable = raw.syllable;
        max_fill = fill;
        return {0, max_word, max_syllable, max_fill};
    }
    max_fill = std::max(max_fill, fill);
    return {0, max_word, max_syllable, max_fill};
}

void ProgressLatch::reset()
{
    initialized = false;
    track_gen = 0;
    seek_epoch = 0;
    max_line = -1;
    max_word = -1;
    max_syllable = -1;
    max_fill = 0.0f;
}

void ProgressLatch::reset(std::uint64_t gen, std::uint64_t epoch)
{
    reset();
    track_gen = gen;
    seek_epoch = epoch;
    initialized = true;
}

LyricProgress ProgressLatch::update(std::uint64_t gen, std::uint64_t epoch,
                                    const LyricProgress &raw)
{
    if (!initialized || track_gen != gen || seek_epoch != epoch)
        reset(gen, epoch);
    const float fill = clamp_fill(raw.fill);
    if (raw.line < 0)
    {
        // Before the first line: remain at the pre-roll latch.
        if (max_line < 0)
            max_fill = std::max(max_fill, fill);
        return {max_line, max_word, max_syllable, max_fill};
    }
    if (raw.line < max_line)
        return {max_line, max_word, max_syllable, max_fill};
    if (raw.line > max_line)
    {
        max_line = raw.line;
        max_word = raw.word;
        max_syllable = raw.syllable;
        max_fill = fill;
        return {max_line, max_word, max_syllable, max_fill};
    }
    // Same line. Clamp word/syllable progress backward and reset fill when a
    // later segment starts, keeping earlier segments permanently complete.
    if (raw.word < max_word)
        return {max_line, max_word, max_syllable, max_fill};
    if (raw.word > max_word)
    {
        max_word = raw.word;
        max_syllable = raw.syllable;
        max_fill = fill;
        return {max_line, max_word, max_syllable, max_fill};
    }
    if (raw.syllable < max_syllable)
        return {max_line, max_word, max_syllable, max_fill};
    if (raw.syllable > max_syllable)
    {
        max_syllable = raw.syllable;
        max_fill = fill;
        return {max_line, max_word, max_syllable, max_fill};
    }
    max_fill = std::max(max_fill, fill);
    return {max_line, max_word, max_syllable, max_fill};
}

void sanitize_line_starts(std::vector<int> &starts_ms)
{
    int prev = 0;
    for (int &v : starts_ms)
    {
        if (v < 0)
            v = 0;
        if (v < prev)
            v = prev;
        prev = v;
    }
}

} // namespace lyrics_clock
