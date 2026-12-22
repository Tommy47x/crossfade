#include "crossfade.h"
#include "test_util.h"
using testutil::check;

#include <cmath>
#include <cstdio>
#include <string>

static bool close_to(double a, double b, double eps = 1e-6)
{
    return std::fabs(a - b) <= eps;
}

int main()
{
    using crossfade::ManualAction;
    using crossfade::NaturalInputs;

    check(crossfade::plan_manual(false, false, false, 0.0, 5.0) == ManualAction::None,
          "manual off");
    check(crossfade::plan_manual(true, false, false, 0.0, 5.0) == ManualAction::Cancel,
          "manual cancel");
    check(crossfade::plan_manual(true, true, false, 0.5, 5.0) == ManualAction::None,
          "manual pending");
    check(crossfade::plan_manual(true, false, true, 4.9, 5.0) == ManualAction::None,
          "manual active before end");
    check(crossfade::plan_manual(true, false, true, 5.0, 5.0) == ManualAction::Finish,
          "manual finish");
    check(crossfade::plan_manual(true, true, false, 1.0, 5.0) == ManualAction::StartFailed,
          "manual start failed");
    check(crossfade::plan_manual(true, true, false, 0.99, 5.0) == ManualAction::None,
          "manual start grace");

    NaturalInputs n;
    n.crossfade_duration = 6.0;
    n.track_duration = 30.0;
    n.position = 26.0;
    n.playing = true;
    n.target_cached = true;
    check(crossfade::should_start_natural(n), "natural normal");

    n.crossfade_duration = 0.0;
    check(!crossfade::should_start_natural(n), "natural disabled");
    n.crossfade_duration = 6.0;

    n.already_fading = true;
    check(!crossfade::should_start_natural(n), "natural already fading");
    n.already_fading = false;

    n.playing = false;
    check(!crossfade::should_start_natural(n), "natural not playing");
    n.playing = true;

    n.loading = true;
    check(!crossfade::should_start_natural(n), "natural loading");
    n.loading = false;

    n.repeat_one = true;
    check(!crossfade::should_start_natural(n), "natural repeat one");
    n.repeat_one = false;

    n.track_duration = 0.0;
    check(!crossfade::should_start_natural(n), "natural unknown duration");
    n.track_duration = 30.0;

    n.position = 0.0;
    check(!crossfade::should_start_natural(n), "natural no position");
    n.position = 20.0;
    check(!crossfade::should_start_natural(n), "natural too early");
    n.position = 26.0;

    n.target_cached = false;
    check(!crossfade::should_start_natural(n), "natural target uncached");
    n.target_cached = true;

    // Fades are capped to half the track, so a long setting still starts on
    // a short track near its end.
    n.crossfade_duration = 20.0;
    n.track_duration = 10.0;
    n.position = 5.1;
    check(crossfade::should_start_natural(n), "natural half-track cap");

    const auto g0 = crossfade::gains(0.0);
    check(close_to(g0.incoming, 0.0) && close_to(g0.outgoing, 1.0), "gain start");
    const auto g1 = crossfade::gains(1.0);
    check(close_to(g1.incoming, 1.0) && close_to(g1.outgoing, 0.0), "gain end");
    const auto gmid = crossfade::gains(0.5);
    check(gmid.incoming > 0.0 && gmid.incoming < 1.0, "gain midpoint in range");
    check(close_to(gmid.incoming * gmid.incoming + gmid.outgoing * gmid.outgoing, 1.0),
          "gain constant power");
    const auto gclamp = crossfade::gains(2.0);
    check(close_to(gclamp.incoming, 1.0) && close_to(gclamp.outgoing, 0.0),
          "gain clamps above one");

    Settings s;
    check(crossfade::audio_filter(s).empty(), "filter off");
    s.volume_normalization = true;
    check(crossfade::audio_filter(s) == "loudnorm=I=-16:TP=-1.5:LRA=11",
          "filter loudnorm");
    check(crossfade::audio_filter(s, "treble=g=-4:f=6500") ==
              "loudnorm=I=-16:TP=-1.5:LRA=11,treble=g=-4:f=6500",
          "warm filter extra chain appended once");
    {
        Settings plain;
        check(crossfade::audio_filter(plain, "treble=g=-4:f=6500") ==
                  "treble=g=-4:f=6500",
              "warm filter works without user filters");
    }
    s.volume_normalization = false;

    // Flat bands are skipped entirely: an enabled-but-flat EQ costs nothing.
    s.eq_enabled = true;
    check(crossfade::audio_filter(s).empty(), "flat eq skipped");
    s.eq_bands[0].gain = 3.0f;
    s.eq_bands[4].gain = -2.0f;
    const std::string eq = crossfade::audio_filter(s);
    check(eq.find("equalizer=f=60.0") != std::string::npos, "filter eq low");
    check(eq.find("equalizer=f=14000.0") != std::string::npos, "filter eq high");
    check(eq.find("g=3.00") != std::string::npos, "filter eq gain");
    check(eq.find("equalizer=") != std::string::npos, "filter eq present");

    s.eq_bands.clear();
    for (int i = 0; i < 31; ++i)
        s.eq_bands.push_back({20.0f * std::pow(10.0f, i / 10.0f), 3.0f, 4.318f});
    const std::string eq31 = crossfade::audio_filter(s);
    size_t count = 0, at = 0;
    while ((at = eq31.find("equalizer=", at)) != std::string::npos)
    {
        ++count;
        at += 10;
    }
    check(count == 31, "filter eq 31 bands");
    // All bands must live in a single lavfi graph: one bridge per band used
    // to give every biquad its own CPU-sized thread pool.
    check(eq31.rfind("lavfi=[", 0) == 0 && eq31.back() == ']',
          "multi-band eq grouped into one lavfi graph");

    s.volume_normalization = true;
    const std::string both = crossfade::audio_filter(s);
    check(both.find("loudnorm") == 0, "filter normalization first");
    check(both.find(",lavfi=[equalizer=f=20.0") != std::string::npos,
          "filter eq after comma");

    // Echo rides in the same filter graph and stays silent while disabled.
    {
        Settings e;
        check(crossfade::audio_filter(e).empty(), "echo off");
        e.echo_enabled = true;
        const std::string echo = crossfade::audio_filter(e);
        check(echo.rfind("aecho=0.85:0.90:120|240|360:", 0) == 0, "echo filter prefix");
        e.echo_enabled = false;
        e.room_eq_bass_db = 1.0f;
        e.echo_enabled = true;
        const std::string combined = crossfade::audio_filter(e);
        check(combined.rfind("lavfi=[", 0) == 0 && combined.back() == ']',
              "echo shares lavfi graph");
        check(combined.find("bass=g=1.00:f=120,aecho=") != std::string::npos,
              "echo follows tone in chain");
    }

    // Room correction: a separate band set applied after the manual EQ, with
    // its headroom trim first in the chain.
    {
        Settings r;
        r.room_eq_enabled = true;
        r.room_eq_preamp = -2.5f;
        r.room_eq_bands.push_back({100.0f, -4.0f, 2.0f});
        const std::string f = crossfade::audio_filter(r);
        check(f.rfind("lavfi=[volume=volume=-2.50dB,", 0) == 0,
              "room eq preamp first");
        check(f.find("equalizer=f=100.0:t=q:w=2.000:g=-4.00") != std::string::npos,
              "room eq band");
        r.room_eq_enabled = false;
        r.room_eq_bass_db = 0.0f;
        r.room_eq_treble_db = 0.0f;
        check(crossfade::audio_filter(r).empty(), "room eq off is silent");

        r.room_eq_bass_db = 2.5f;
        r.room_eq_treble_db = -1.5f;
        const std::string tone = crossfade::audio_filter(r);
        check(tone.find("bass=g=2.50:f=120") != std::string::npos, "live bass shelf");
        check(tone.find("treble=g=-1.50:f=4000") != std::string::npos, "live treble shelf");
        check(tone.find("equalizer=") == std::string::npos, "tone alone adds no room bands");

        // Shelf filters are `af` entries too: kept separate they each cost a
        // CPU-sized libavfilter pool, so they must share the single graph.
        r.room_eq_enabled = true;
        r.room_eq_preamp = -3.0f;
        for (int i = 0; i < 4; ++i)
            r.room_eq_bands.push_back({200.0f * (i + 1), -3.0f, 2.0f});
        const std::string all = crossfade::audio_filter(r);
        check(all.rfind("lavfi=[", 0) == 0 && all.back() == ']',
              "room eq and tone share one lavfi graph");
        check(all.find("lavfi=[") == all.rfind("lavfi=["), "only one lavfi graph");
    }

    if (testutil::failures == 0)
        std::printf("crossfade: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
