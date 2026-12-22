#pragma once

// AutoMix / plain Crossfade settings: independent gates plus migration from
// the legacy unified `crossfade_mode` (0 Off, 1 Crossfade, 2 Smart AutoMix)
// and old `crossfade_duration` key.

#include "types.h"
#include "json_util.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace mixsettings
{

constexpr float kDefaultCrossfadeSec = 5.0f;
constexpr float kMinCrossfadeSec = 1.0f;
constexpr float kMaxCrossfadeSec = 12.0f;
// Smart AutoMix always falls back to a plain crossfade. When the user turned
// the plain crossfade off (or left it at 0 s), use this safe default.
constexpr float kAutomixFallbackSec = 4.0f;

inline bool has_key(const std::string &json, const char *key)
{
    return json.find(std::string("\"") + key + "\"") != std::string::npos;
}

inline void sanitize(Settings &s)
{
    if (!std::isfinite(s.crossfade_sec))
        s.crossfade_sec = kDefaultCrossfadeSec;
    s.crossfade_sec = std::clamp(s.crossfade_sec, 0.0f, kMaxCrossfadeSec);
    if (s.crossfade_enabled && s.crossfade_sec < kMinCrossfadeSec)
        s.crossfade_sec = kMinCrossfadeSec;
    s.automix_max_tempo_pct = std::clamp(s.automix_max_tempo_pct, 4, 8);
    s.automix_transition_length = std::clamp(s.automix_transition_length, 0, 3);
    s.automix_analyzer = std::clamp(s.automix_analyzer, 0, 1);
}

inline void apply_fields_from_json(Settings &s, const std::string &json)
{
    if (json.empty())
        return;
    auto get_bool = [&](const char *key, bool fallback) {
        return has_key(json, key) ? jsonutil::get_bool(json, key, fallback) : fallback;
    };
    auto get_float = [&](const char *key, float fallback) {
        return has_key(json, key)
                   ? static_cast<float>(jsonutil::get_double(json, key, fallback))
                   : fallback;
    };

    float duration = s.crossfade_sec;
    const bool have_duration = has_key(json, "crossfade_sec") ||
                               has_key(json, "crossfade_duration");
    if (has_key(json, "crossfade_sec"))
        duration = get_float("crossfade_sec", duration);
    else if (has_key(json, "crossfade_duration"))
        duration = get_float("crossfade_duration", duration);

    if (has_key(json, "crossfade_enabled"))
    {
        s.crossfade_enabled = get_bool("crossfade_enabled", s.crossfade_enabled);
        if (has_key(json, "automix_enabled"))
            s.automix_enabled = get_bool("automix_enabled", s.automix_enabled);
        else
            s.automix_enabled = false;
    }
    else if (has_key(json, "crossfade_mode"))
    {
        const int mode = std::clamp(
            (int)std::lround(jsonutil::get_double(json, "crossfade_mode", 1.0)), 0, 2);
        if (mode == 0)
        {
            s.crossfade_enabled = false;
            s.automix_enabled = false;
        }
        else if (mode == 1)
        {
            s.crossfade_enabled = duration > 0.05f;
            s.automix_enabled = false;
        }
        else
        {
            // Legacy Smart AutoMix: keep the plain fallback available when a
            // duration was configured; a disabled delay falls back to 4 s.
            s.crossfade_enabled = duration > 0.05f;
            s.automix_enabled = true;
        }
    }
    else if (have_duration)
    {
        // Pre-AutoMix config (crossfade only).
        s.crossfade_enabled = duration > 0.05f;
        s.automix_enabled = false;
    }
    else if (has_key(json, "automix_enabled"))
    {
        s.crossfade_enabled = false;
        s.automix_enabled = get_bool("automix_enabled", false);
    }

    if (!s.crossfade_enabled && duration <= 0.05f &&
        (has_key(json, "crossfade_enabled") || has_key(json, "crossfade_mode")))
        duration = kDefaultCrossfadeSec;
    s.crossfade_sec = duration;

    s.automix_respect_album =
        get_bool("automix_respect_album", s.automix_respect_album);
    s.automix_bass_swap = get_bool("automix_bass_swap", s.automix_bass_swap);
    s.automix_trim_silence =
        get_bool("automix_trim_silence", s.automix_trim_silence);
    if (has_key(json, "automix_max_tempo_pct"))
        s.automix_max_tempo_pct = (int)std::lround(
            get_float("automix_max_tempo_pct", (float)s.automix_max_tempo_pct));
    if (has_key(json, "automix_transition_length"))
        s.automix_transition_length = (int)std::lround(
            get_float("automix_transition_length", (float)s.automix_transition_length));
    if (has_key(json, "automix_analyzer"))
        s.automix_analyzer =
            (int)std::lround(get_float("automix_analyzer", (float)s.automix_analyzer));

    sanitize(s);
}

inline std::string fields_json(const Settings &s)
{
    std::string out;
    auto bool_str = [](bool v) { return v ? "true" : "false"; };
    out += "\"crossfade_enabled\":";
    out += bool_str(s.crossfade_enabled);
    out += ",\"crossfade_sec\":";
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.4f",
                      (double)std::clamp(s.crossfade_sec, 0.0f, kMaxCrossfadeSec));
        out += buf;
    }
    out += ",\"automix_enabled\":";
    out += bool_str(s.automix_enabled);
    out += ",\"automix_respect_album\":";
    out += bool_str(s.automix_respect_album);
    out += ",\"automix_bass_swap\":";
    out += bool_str(s.automix_bass_swap);
    out += ",\"automix_trim_silence\":";
    out += bool_str(s.automix_trim_silence);
    out += ",\"automix_max_tempo_pct\":";
    out += std::to_string(std::clamp(s.automix_max_tempo_pct, 4, 8));
    out += ",\"automix_transition_length\":";
    out += std::to_string(std::clamp(s.automix_transition_length, 0, 3));
    out += ",\"automix_analyzer\":";
    out += std::to_string(std::clamp(s.automix_analyzer, 0, 1));
    return out;
}

inline bool plain_crossfade_active(const Settings &s)
{
    return s.crossfade_enabled && s.crossfade_sec > 0.05f;
}

inline float fallback_crossfade_sec(const Settings &s)
{
    if (!plain_crossfade_active(s))
        return kAutomixFallbackSec;
    return std::clamp(s.crossfade_sec, kMinCrossfadeSec, kMaxCrossfadeSec);
}

} // namespace mixsettings
