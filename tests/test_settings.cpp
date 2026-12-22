#include "types.h"
#include "mix_settings.h"
#include "test_util.h"
using testutil::check;

#include <cmath>
#include <cstdio>
#include <string>

int main()
{
    Settings s;
    check(s.crossfade_enabled && s.crossfade_sec == 5.0f, "default plain crossfade");
    check(!s.automix_enabled, "default automix off");
    check(s.automix_respect_album && s.automix_bass_swap && s.automix_trim_silence,
          "default automix guardrail toggles");
    check(s.automix_max_tempo_pct == 6 && s.automix_transition_length == 0 &&
              s.automix_analyzer == 0,
          "default automix tuning");
    check(!s.skip_crossfade_enabled, "default skip crossfade");
    check(s.repeat_mode == 1, "default repeat all");
    check(!s.shuffle_enabled, "default shuffle off");
    check(s.ui_scale == 1.0f && s.ui_text_scale == 1.0f, "default ui scale");
    check(s.animations == 2, "default animations");
    check(s.max_refresh_hz == 0, "default refresh follows the display");
    check(!s.safe_mode, "default safe mode");
    check(s.check_for_updates, "default update checks on");
    check(!s.low_power, "default low power off");
    check(s.low_power_on_battery, "default low power on battery");
    check(s.backdrop_shader, "default shader");
    check(s.warm_stream_resolver, "default warm resolver");
    check(s.playback_speed == 1.0f, "default speed");
    check(!s.playback_pitch_follows_speed, "default pitch correction on");
    check(!s.eq_enabled, "default eq");
    check(!s.echo_enabled, "default echo");
    check(s.echo_delay_ms == 120.0f && s.echo_mix > 0.0f, "default echo tuning");
    check(s.ytdl_browser == "firefox", "default browser");
    check(s.auth_mode == "browser", "default auth");
    check(s.party.public_reach(), "party defaults to a public link");
    check(s.party.tunnel_path.empty(), "default cloudflared path");
    check(!s.party.allow_controls, "guest controls default off");
    check(!s.glow_separators, "glowing separators default off");
    check(!s.vim_navigation, "vim navigation default off");

    Settings a, b;
    check(a == b, "defaults compare equal");
    b.crossfade_sec = 1.0f;
    check(!(a == b), "crossfade change compares unequal");
    b = a;
    b.crossfade_enabled = false;
    check(!(a == b), "crossfade gate compares unequal");
    b = a;
    b.automix_enabled = true;
    check(!(a == b), "automix gate compares unequal");
    b = a;
    b.safe_mode = true;
    check(!(a == b), "safe mode change compares unequal");
    b = a;
    b.max_refresh_hz = 144;
    check(!(a == b), "refresh cap change compares unequal");
    b = a;
    b.low_power = true;
    check(!(a == b), "low power change compares unequal");
    b = a;
    b.vim_navigation = true;
    check(!(a == b), "vim navigation change compares unequal");
    b = a;
    b.low_power_on_battery = false;
    check(!(a == b), "low power battery change compares unequal");
    b = a;
    b.eq_enabled = true;
    check(!(a == b), "eq change compares unequal");
    b = a;
    b.echo_enabled = true;
    check(!(a == b), "echo change compares unequal");
    b = a;
    b.ui_elements["bottom_art"] = 1.2f;
    check(!(a == b), "ui element change compares unequal");
    b = a;
    b.party.allow_duplicates = !b.party.allow_duplicates;
    check(!(a == b), "party setting change compares unequal");
    b = a;
    b.party.reach = "lan";
    check(!(a == b), "party reach change compares unequal");
    b = a;
    b.party.tunnel_path = "/opt/cloudflared";
    check(!(a == b), "party tunnel path change compares unequal");
    b = a;
    b.party.allow_controls = true;
    check(!(a == b), "party guest controls change compares unequal");

    // ---- Legacy crossfade_mode / crossfade_duration migration ----
    {
        Settings m;
        mixsettings::apply_fields_from_json(m, "{\"crossfade_mode\":0,\"crossfade_duration\":5}");
        check(!m.crossfade_enabled && !m.automix_enabled, "legacy Off disables both");
        m = Settings{};
        mixsettings::apply_fields_from_json(m, "{\"crossfade_mode\":1,\"crossfade_duration\":7.5}");
        check(m.crossfade_enabled && !m.automix_enabled &&
                  std::fabs(m.crossfade_sec - 7.5f) < 1e-4f,
              "legacy Crossfade enables plain only");
        m = Settings{};
        mixsettings::apply_fields_from_json(m, "{\"crossfade_mode\":2,\"crossfade_duration\":12.36}");
        check(m.crossfade_enabled && m.automix_enabled &&
                  std::fabs(m.crossfade_sec - 12.0f) < 1e-4f,
              "legacy Smart AutoMix enables AutoMix + capped plain fallback");
        m = Settings{};
        mixsettings::apply_fields_from_json(m, "{\"crossfade_mode\":2,\"crossfade_duration\":0}");
        check(!m.crossfade_enabled && m.automix_enabled, "legacy AutoMix with 0s plain");
        check(std::fabs(mixsettings::fallback_crossfade_sec(m) - 4.0f) < 1e-4f,
              "AutoMix 4.0s fallback when plain disabled");
        m = Settings{};
        mixsettings::apply_fields_from_json(m, "{\"crossfade_duration\":6.0}");
        check(m.crossfade_enabled && !m.automix_enabled &&
                  std::fabs(m.crossfade_sec - 6.0f) < 1e-4f,
              "pre-AutoMix config migrates to plain crossfade");
        m = Settings{};
        mixsettings::apply_fields_from_json(
            m, "{\"crossfade_enabled\":false,\"crossfade_sec\":8,\"automix_enabled\":true}");
        check(!m.crossfade_enabled && m.automix_enabled &&
                  std::fabs(mixsettings::fallback_crossfade_sec(m) - 4.0f) < 1e-4f,
              "independent gates load and fallback to 4s");
        Settings n;
        n.crossfade_enabled = false;
        n.crossfade_sec = 9.0f;
        n.automix_enabled = true;
        n.automix_max_tempo_pct = 8;
        n.automix_transition_length = 3;
        n.automix_analyzer = 1;
        n.automix_trim_silence = false;
        mixsettings::apply_fields_from_json(n, "{" + mixsettings::fields_json(n) + "}");
        check(!n.crossfade_enabled && n.automix_enabled &&
                  std::fabs(n.crossfade_sec - 9.0f) < 1e-4f &&
                  n.automix_max_tempo_pct == 8 && n.automix_transition_length == 3 &&
                  n.automix_analyzer == 1 && !n.automix_trim_silence,
              "new mix settings JSON round-trip");
        Settings p;
        p.crossfade_enabled = true;
        p.crossfade_sec = 12.0f;
        check(std::fabs(mixsettings::fallback_crossfade_sec(p) - 12.0f) < 1e-4f,
              "AutoMix fallback uses plain duration when enabled");
    }

    if (testutil::failures == 0)
        std::printf("settings: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
