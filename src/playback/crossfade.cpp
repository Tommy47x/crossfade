#include "crossfade.h"
#include "tunables.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace crossfade
{
ManualAction plan_manual(bool manual, bool pending, bool active, double elapsed,
                         double seconds)
{
    if (!manual)
        return ManualAction::None;
    if (!pending && !active)
        return ManualAction::Cancel;
    if (active && elapsed >= seconds)
        return ManualAction::Finish;
    if (!active && elapsed >= 1.0)
        return ManualAction::StartFailed;
    return ManualAction::None;
}

bool should_start_natural(const NaturalInputs &in)
{
    if (in.crossfade_duration <= 0.0)
        return false;
    if (in.already_fading)
        return false;
    if (!in.playing || in.loading)
        return false;
    if (in.repeat_one)
        return false;
    if (in.track_duration <= 0.0)
        return false;

    const double cf = std::min(in.crossfade_duration,
                               in.track_duration * tunable("playback.crossfade_cap_fraction"));
    if (cf <= 0.0)
        return false;
    if (in.position <= 0.0 || in.track_duration - in.position > cf)
        return false;
    return in.target_cached;
}

Gains gains(double progress)
{
    const double t = std::clamp(progress, 0.0, 1.0);
    // Humans hear loudness roughly as amplitude^0.6 (Stevens' law), so an
    // equal-gain ramp sounds like it is over after ~1/3 of its length. Raising
    // the incoming gain to t^(1/0.6) makes its perceived level rise linearly
    // across the whole fade. The outgoing gain is the constant-power
    // complement (in^2 + out^2 == 1), so the two tracks' powers sum to one and
    // the overall level doesn't sag in the middle.
    Gains g;
    g.incoming = std::pow(t, 1.0 / 0.6);
    g.outgoing = std::sqrt(std::max(0.0, 1.0 - g.incoming * g.incoming));
    return g;
}

std::string audio_filter(const Settings &s, const std::string &extra_chain)
{
    std::string af;
    auto add_str = [&af](const std::string &filter) {
        if (filter.empty())
            return;
        if (!af.empty())
            af += ',';
        af += filter;
    };
    auto add = [&](const char *filter) { add_str(filter); };
    if (s.volume_normalization)
    {
        char norm[96];
        std::snprintf(norm, sizeof(norm), "loudnorm=I=%g:TP=%g:LRA=%g",
                      (double)tunable("playback.normalize_i"),
                      (double)tunable("playback.normalize_tp"),
                      (double)tunable("playback.normalize_lra"));
        af = norm;
    }
    // Everything that shapes the response goes into one chain. mpv bridges
    // each top-level `af` filter through libavfilter separately, and every
    // bridged filter gets its own executor pool sized to the CPU count: a
    // 32-band room correction spawned ~260 threads (8 per band), and adding
    // the bass/treble shelves as separate entries cost two more pools. One
    // `lavfi=[...]` graph keeps a single pool, with the same filters in the
    // same order.
    std::string chain;
    auto append_chain = [&chain](const char *filter) {
        if (!chain.empty())
            chain += ',';
        chain += filter;
    };
    if (s.skip_silence)
    {
        // Leading silence only. `stop_periods` would buffer the whole stream
        // to find the tail, which delays playback and breaks gapless hand-off.
        append_chain("silenceremove=start_periods=1:start_duration=0.05:"
                     "start_silence=0.02:start_threshold=-50dB");
    }
    auto append_band = [&](const EqBand &b) {
        if (std::fabs(b.gain) < 0.05f || b.freq < 20.0f || b.freq > 20000.0f)
            return; // flat bands cost nothing
        char band[80];
        std::snprintf(band, sizeof(band), "equalizer=f=%.1f:t=q:w=%.3f:g=%.2f",
                      (double)b.freq, (double)b.q, (double)b.gain);
        append_chain(band);
    };
    if (s.eq_enabled)
        for (const EqBand &b : s.eq_bands)
            append_band(b);
    if (s.room_eq_enabled)
    {
        // Trim first so boosted room filters cannot clip the output.
        if (s.room_eq_preamp < -0.05f)
        {
            char trim[48];
            std::snprintf(trim, sizeof(trim), "volume=volume=%.2fdB",
                          (double)s.room_eq_preamp);
            append_chain(trim);
        }
        for (const EqBand &b : s.room_eq_bands)
            append_band(b);
    }
    // Live tone trim. Deliberately independent of room_eq_enabled: moving a
    // tone slider should be audible immediately, even before a measurement is
    // applied (and it is not part of the plotted correction).
    if (std::fabs(s.room_eq_bass_db) >= 0.05f)
    {
        char shelf[56];
        std::snprintf(shelf, sizeof(shelf), "bass=g=%.2f:f=120", (double)s.room_eq_bass_db);
        append_chain(shelf);
    }
    if (std::fabs(s.room_eq_treble_db) >= 0.05f)
    {
        char shelf[56];
        std::snprintf(shelf, sizeof(shelf), "treble=g=%.2f:f=4000",
                      (double)s.room_eq_treble_db);
        append_chain(shelf);
    }
    if (s.echo_enabled)
    {
        const double delay = std::clamp((double)s.echo_delay_ms, 40.0, 400.0);
        const double decay = std::clamp((double)s.echo_decay, 0.0, 0.90);
        const double mix = std::clamp((double)s.echo_mix, 0.0, 0.90);
        if (mix > 0.0005)
        {
            // Three tapering repeats after the dry signal. `decay` shapes how
            // quickly the tail falls away, `mix` sets its initial level.
            char echo[160];
            std::snprintf(echo, sizeof(echo),
                          "aecho=0.85:0.90:%.0f|%.0f|%.0f:%.3f|%.3f|%.3f",
                          delay, delay * 2.0, delay * 3.0,
                          mix, mix * decay, mix * decay * decay);
            append_chain(echo);
        }
    }
    if (!extra_chain.empty())
        append_chain(extra_chain.c_str());
    if (!chain.empty())
    {
        if (chain.find(',') == std::string::npos)
            add_str(chain); // a single filter is already one bridge
        else
            add_str("lavfi=[" + chain + "]");
    }
    return af;
}
} // namespace crossfade
