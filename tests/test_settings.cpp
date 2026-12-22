#include "types.h"
#include "test_util.h"
using testutil::check;

#include <cstdio>

int main()
{
    Settings s;
    check(s.crossfade_duration == 5.0f, "default crossfade");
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
    b.crossfade_duration = 1.0f;
    check(!(a == b), "crossfade change compares unequal");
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

    if (testutil::failures == 0)
        std::printf("settings: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
