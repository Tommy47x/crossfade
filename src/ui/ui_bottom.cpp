#include "ui.h"
#include "tunables.h"
#include "ui_backdrop.h"
#include "ui_icons.h"
#include "ui_components.h"
#include "ui_kbd.h"
#include "ui_layout.h"
#include "ui_seek.h"
#include "ui_theme.h"
#include "mpvplayer.h"
#include "texture.h"
#include "power.h"
#include "shortcuts.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

static constexpr float kTau = 6.28318530717958647692f;
static std::unordered_map<ImGuiID, float> g_control_hover;
// Sub-percent remainder for wheel-over-volume: touchpads send tiny deltas.
static float s_vol_wheel_accum = 0.0f;

template <typename LabelFn>
static bool draw_progress_bar(const char *id, float *value01, float width, float height,
                              ImU32 fill_color, ImU32 bg_color, LabelFn hover_label)
{
    ImGuiIO &io = ImGui::GetIO();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, height));
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    bool changed = false;

    if (active && width > 0.0f)
    {
        float t = (io.MousePos.x - pos.x) / width;
        t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        *value01 = t;
        changed = true;
    }

    const float track_h = (hovered || active) ? ui_px(4.5f) : ui_px(3.0f);
    const float track_y = pos.y + (height - track_h) * 0.5f;
    if (hovered || active)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(pos.x, track_y), ImVec2(pos.x + width, track_y + track_h), bg_color, track_h * 0.5f);

    float fill_w = width * (*value01 < 0.0f ? 0.0f : (*value01 > 1.0f ? 1.0f : *value01));
    if (fill_w > 0.5f)
        dl->AddRectFilled(ImVec2(pos.x, track_y), ImVec2(pos.x + fill_w, track_y + track_h), fill_color, track_h * 0.5f);
    if (hovered || active)
    {
        const float kr = active ? ui_px(5.6f) : ui_px(4.8f);
        const ImVec2 kc(pos.x + fill_w, track_y + track_h * 0.5f);
        dl->AddCircleFilled(ImVec2(kc.x, kc.y + ui_px(1.0f)), kr + 1.0f,
                            IM_COL32(0, 0, 0, ui_theme_is_light() ? 34 : 80), 20);
        dl->AddCircleFilled(kc, kr, IM_COL32(250, 250, 252, 250), 20);
        dl->AddCircle(kc, kr, fill_color, 20, ui_px(1.4f));
    }

    if ((hovered || active) && width > 0.0f)
    {
        float hover_t = active ? *value01 : (io.MousePos.x - pos.x) / width;
        hover_t = hover_t < 0.0f ? 0.0f : (hover_t > 1.0f ? 1.0f : hover_t);
        std::string label = hover_label(hover_t);
        if (!label.empty())
            ImGui::SetTooltip("%s", label.c_str());
    }
    return changed;
}

static std::string fmt_time(int secs)
{
    if (secs < 0)
        secs = 0;
    int m = secs / 60, s = secs % 60;
    return std::to_string(m) + ":" + (s < 10 ? "0" : "") + std::to_string(s);
}

static void draw_round_control(AppState &state, const char *id, UiIcon icon, float size,
                               bool primary, bool active, const char *tip)
{
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(size, size));
    const ui_kbd::ItemResult kb = ui_kbd::item(size * 0.5f);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool pressed = ImGui::IsItemActive();
    const bool clicked = ImGui::IsItemClicked() || kb.activated;

    ui_prune_hover_map(g_control_hover);
    float &hover_t = g_control_hover[ImGui::GetItemID()];
    const float target = pressed ? -0.7f : (hovered ? 1.0f : 0.0f);
    hover_t = ui_anim_approach(hover_t, target, 18.0f);
    if (ui_animations_enabled() && fabsf(hover_t - target) > 0.002f)
        ui_anim_request();
    const float scale = ui_animations_enabled() ? 1.0f + 0.045f * hover_t : 1.0f;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 c(pos.x + size * 0.5f, pos.y + size * 0.5f);
    const float r = size * 0.5f * scale;
    if (primary)
        dl->AddCircleFilled(c, r, ui_accent_u32(hovered ? 1.0f : 0.92f), 36);
    else if (hovered || active)
        dl->AddCircleFilled(c, r, active ? ui_accent_u32(0.18f) : ui_overlay_u32(0.07f), 32);
    const ImU32 col = primary ? ui_col(ui_c().on_accent)
                              : (active ? ui_accent_text_u32() : (hovered ? ui_text_u32() : ui_text_dim_u32()));
    ui_draw_icon(dl, icon, c, size * (primary ? 0.40f : 0.36f) * scale, col, primary ? 1.6f : 1.5f);
    if (tip && hovered)
        ImGui::SetTooltip("%s", tip);
    if (clicked)
    {
        if (icon == UiIcon::Play)
            state.user_play_requested = true;
        else if (icon == UiIcon::Pause)
            state.user_pause_requested = true;
        else if (icon == UiIcon::Prev)
            state.prev_requested = true;
        else if (icon == UiIcon::Next)
            state.next_requested = true;
    }
}

void ui_toggle_immersive_lyrics(AppState &state)
{
    if (state.lyrics_immersive)
    {
        state.lyrics_immersive = false;
    }
    else
    {
        const Track display = lyrics_display_track(state);
        if (!display.id.empty())
        {
            // The takeover works without lyrics too: it falls back to the
            // cover/title/artist card and shows "loading" or "no lyrics".
            state.lyrics_immersive = true;
            state.settings.lyrics_panel_open = true;
            save_settings(state.settings);
            auto snap = std::atomic_load(&state.lyrics);
            const bool have = snap && snap->track_id == display.id && snap->lyrics.ok;
            if (!have)
            {
                state.lyrics_requested_id = state.current_track_id;
                state.lyrics_refresh_requested = true;
            }
        }
        else
        {
            // Nothing playing: let the docked panel show the empty state.
            state.settings.lyrics_panel_open = true;
            save_settings(state.settings);
        }
    }
    state.repaint_requested = true;
}

void draw_bottom_bar(AppState &state, MpvPlayer &player)
{
    ImGuiIO &io = ImGui::GetIO();
    const AppLayout l = ui_compute_layout(state, io);
    const UiMetrics &m = ui_m();
    const float bar_h = l.bottom_h;
    const float bar_w = io.DisplaySize.x;

    ScopedNoMinSize no_min_size;
    ImGui::SetNextWindowPos(l.bottom_pos);
    ImGui::SetNextWindowSize(l.bottom_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_backdrop_window_bg());
    ImGui::Begin("BottomBar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();

    // Republished below if the volume control is visible; a finger landing in
    // it is treated as a drag instead of a scroll.
    ui_set_touch_drag_zone(false, 0.0f, 0.0f, 0.0f, 0.0f);

    // The separator between the main UI and the bar doubles as the seek
    // indicator: it fills with accent as the track progresses, and the strip
    // can be clicked / dragged to seek. The knob rides a spring (slightly
    // under-damped, so it overshoots and settles with a bounce) and a sine
    // wave ripples along the line while the strip is hovered.
    {
        const bool fading = state.crossfade_active;
        const bool show_incoming = fading && state.crossfade_progress >= 0.5f;
        // The immersive takeover covers the bar; its foreground-draw-list knob
        // and hover wave would otherwise render on top of the lyrics.
        const bool bar_hidden = state.lyrics_immersive;
        // The knob and hover waves live in the foreground draw list, which
        // would paint them over any open popup/menu. Hide them while one is
        // up; the seek hitbox itself stays alive.
        const bool popup_open = ImGui::IsPopupOpen(
            "", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        float edge_pos = show_incoming ? (float)state.crossfade_position
                                       : (float)player.cached_time_pos();
        float edge_dur = show_incoming ? (float)state.crossfade_duration
                                       : (float)player.cached_duration();
        if (edge_pos < 0.0f)
            edge_pos = 0.0f;
        const bool have_dur = edge_dur > 0.0f;
        const bool seekable = !state.crossfade_active;
        const float edge_frac = have_dur ? std::clamp(edge_pos / edge_dur, 0.0f, 1.0f) : 0.0f;
        const PlaybackTimeline timeline =
            state.crossfade_active ? PlaybackTimeline{}
                                   : ui_playback_timeline(state, player);

        static bool s_edge_seeking = false;
        static float s_knob_frac = -1.0f;   // spring position (0..1 of the bar)
        static float s_knob_vel = 0.0f;     // spring velocity
        static float s_knob_r = 0.0f;       // spring radius
        static float s_knob_rvel = 0.0f;    // spring radius velocity
        static float s_hover_amt = 0.0f;    // eased 0..1 hover weight (drives the wave)
        static double s_hold_until = 0.0;   // after a seek: trust the seeked frac until mpv catches up
        static float s_hold_frac = 0.0f;

        if (!seekable || bar_hidden)
        {
            s_edge_seeking = false;
            s_hold_until = 0.0;
        }
        const float edge_hover_h = 12.0f * m.layout_scale;
        const bool edge_hover = have_dur && seekable && !bar_hidden &&
                                ImGui::IsMouseHoveringRect(
                                    ImVec2(wp.x, wp.y),
                                    ImVec2(wp.x + ws.x, wp.y + edge_hover_h));
        if (edge_hover)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsMouseClicked(0))
                s_edge_seeking = true;
        }
        const float mouse_frac = std::clamp((io.MousePos.x - wp.x) / ws.x, 0.0f, 1.0f);
        // Touchscreens: the seek strip also opts into direct manipulation, so
        // a finger drags the progress line instead of scrolling the page. The
        // seek itself still happens once, on release (see below); the spring
        // follows the finger in the meantime.
        if (have_dur && seekable)
            ui_add_touch_drag_zone(wp.x, wp.y, wp.x + ws.x,
                                   wp.y + std::max(edge_hover_h * 2.0f,
                                                   20.0f * m.layout_scale));
        if (s_edge_seeking && !ImGui::IsMouseDown(0))
        {
            // Seek once on release (same semantics as the in-bar seek bar,
            // so a drag doesn't hammer mpv with seeks). The spring keeps
            // gliding to the seeked position while mpv reports it back.
            player.seek(mouse_frac * edge_dur);
            s_hold_frac = mouse_frac;
            s_hold_until = ImGui::GetTime() + 0.7;
            s_edge_seeking = false;
        }

        const double now = ImGui::GetTime();
        const float dt = std::min(io.DeltaTime, 0.05f); // spring stays stable across hitches

        // Spring target: the mouse while grabbing, the seeked fraction during
        // the post-seek hold, otherwise the reported play position.
        const float spring_target = s_edge_seeking ? mouse_frac
                                    : now < s_hold_until ? s_hold_frac
                                    : edge_frac;
        const bool interacting = edge_hover || s_edge_seeking;
        // Keep the spring alive only while the user is interacting or for a
        // short settle window after a seek. During steady playback the target
        // moves by a fraction of a pixel per frame; integrating the spring
        // there used to request a frame every time and pin the loop at 60 FPS.
        const bool settling = now < s_hold_until + 0.75;
        const bool animate_spring = interacting || settling;

        s_hover_amt += ((interacting ? 1.0f : 0.0f) - s_hover_amt) *
                       std::min(1.0f, dt * 10.0f);

        // ---- Position spring ----
        // While grabbing: stiff + heavily damped (tracks the cursor). While
        // free: softer and under-damped, so a seek lands with a small bounce.
        const float k = s_edge_seeking ? 380.0f : 170.0f;
        const float d = s_edge_seeking ? 30.0f : 12.5f;
        if (s_knob_frac < 0.0f)
        {
            s_knob_frac = edge_frac;
            s_knob_vel = 0.0f;
        }
        else if (!animate_spring)
        {
            // Steady playback: snap to the reported position. The progress
            // line is a slow indicator; an eased sub-pixel chase is invisible.
            s_knob_frac = spring_target;
            s_knob_vel = 0.0f;
        }
        else if (!s_edge_seeking && now >= s_hold_until &&
                 std::fabs(spring_target - s_knob_frac) > 0.15f)
        {
            s_knob_frac = spring_target; // track change / scrub elsewhere: snap, don't sweep back
            s_knob_vel = 0.0f;
        }
        else
        {
            s_knob_vel += (spring_target - s_knob_frac) * k * dt;
            s_knob_vel *= std::exp(-d * dt);
            s_knob_frac += s_knob_vel * dt;
            s_knob_frac = std::clamp(s_knob_frac, -0.02f, 1.02f);
            if (std::fabs(spring_target - s_knob_frac) < 0.0004f && std::fabs(s_knob_vel) < 0.002f)
            {
                s_knob_frac = spring_target; // settled: snap to kill denormal creep
                s_knob_vel = 0.0f;
            }
        }

        // ---- Radius spring (same integrator; pops on grab, settles when idle) ----
        const float r_target = have_dur ? ((s_edge_seeking ? 9.5f : edge_hover ? 7.0f : 4.0f) *
                                            m.layout_scale)
                                        : 0.0f;
        if (!animate_spring)
        {
            s_knob_r = r_target;
            s_knob_rvel = 0.0f;
        }
        else
        {
            s_knob_rvel += (r_target - s_knob_r) * 300.0f * dt;
            s_knob_rvel *= std::exp(-16.0f * dt);
            s_knob_r += s_knob_rvel * dt;
            if (std::fabs(r_target - s_knob_r) < 0.02f && std::fabs(s_knob_rvel) < 0.05f)
            {
                s_knob_r = r_target;
                s_knob_rvel = 0.0f;
            }
        }

        const float display_frac = std::clamp(s_knob_frac, 0.0f, 1.0f);
        const float edge_h = (edge_hover || s_edge_seeking) ? 4.0f : 2.0f;
        const float edge_mid_y = wp.y + edge_h * 0.5f;
        const bool show_preview =
            have_dur && seekable && !bar_hidden && (edge_hover || s_edge_seeking) &&
            !popup_open;
        const SeekHoverInfo edge_hover_info =
            show_preview
                ? ui_seek_hover_info(timeline, io.MousePos.x, wp.x, ws.x,
                                     (double)edge_dur, s_edge_seeking,
                                     (double)mouse_frac * edge_dur)
                : SeekHoverInfo{};
        if (state.settings.classic_separators)
            dl->AddRectFilled(ImVec2(wp.x, wp.y), ImVec2(wp.x + ws.x, wp.y + edge_h),
                              ui_border_u32());
        // Buffered ranges stay off the large top-edge bar; the inline seek
        // bar and the fullscreen dock are the place for that readout.
        if (display_frac > 0.0f)
            dl->AddRectFilled(ImVec2(wp.x, wp.y),
                              ImVec2(wp.x + ws.x * display_frac, wp.y + edge_h),
                              ui_accent_u32());

        // Foreground list: the knob pokes above the bar's top edge, but this
        // window's clip rectangle starts there -- the foreground list isn't
        // clipped, so the full circle stays visible.
        ImDrawList *fdl = ImGui::GetForegroundDrawList();

        // ---- Hover waves: a layered sine field travelling along the line ----
        // Three phase-shifted strokes over a soft filled ribbon between two
        // counter-phased curves, so the effect reads as water with width
        // rather than a single wobbly line. ~5 sampled curves of 48 segments
        // -- a few hundred vertices, all stateless.
        const float wave_amp = 3.0f * m.layout_scale * s_hover_amt;
        const float wave_mid_y = wp.y + edge_h * 0.5f;
        const float wave_tt = (float)now;
        auto chapter_wave_y = [&](float x) -> float
        {
            if (wave_amp <= 0.05f)
                return wave_mid_y;
            const float fx = std::clamp((x - wp.x) / std::max(1.0f, ws.x), 0.0f, 1.0f);
            const float s = std::sin(fx * ws.x *
                                         (6.2831853f / (240.0f * std::max(0.001f, m.layout_scale))) -
                                     wave_tt * 3.2f);
            const float edge_fade = 0.55f + 0.45f * std::sin(fx * 3.14159265f);
            return wave_mid_y + s * wave_amp * edge_fade;
        };
        if (!bar_hidden && !popup_open && wave_amp > 0.15f)
        {
            const float tt = (float)now;
            const float mid_y = wp.y + edge_h * 0.5f;
            const int N = 48;

            auto wave_y = [&](float fx, float k_wl, float speed, float phase)
            {
                return std::sin(fx * ws.x * (6.2831853f / (k_wl * m.layout_scale)) -
                                tt * speed + phase);
            };

            // Soft body: the main curve drawn as three nested strokes --
            // wide + faint to thin + bright -- reads as a glowing band with
            // real width (a concave fill would need tessellation; this
            // doesn't).
            {
                const float wl = 240.0f, speed = 3.2f;
                struct Body
                {
                    float amp, alpha, thickness;
                };
                const Body body[] = {
                    {1.00f, 0.07f, 7.0f}, // wide haze
                    {1.00f, 0.14f, 4.0f}, // mid glow
                    {0.90f, 0.40f, 2.2f}, // bright core
                };
                for (const Body &B : body)
                {
                    const float amp = wave_amp * B.amp;
                    fdl->PathClear();
                    for (int i = 0; i <= N; ++i)
                    {
                        const float fx = (float)i / (float)N;
                        const float y = mid_y + wave_y(fx, wl, speed, 0.0f) * amp;
                        fdl->PathLineTo(ImVec2(wp.x + ws.x * fx, y));
                    }
                    fdl->PathStroke(ui_accent_u32(B.alpha * s_hover_amt), 0,
                                    B.thickness * m.layout_scale);
                }
            }

            // Stroke layers: three travelling sines at different wavelengths
            // and speeds, brightest at the centre, haze at the edges.
            struct WaveLayer
            {
                float wl, speed, phase, amp, alpha, thickness;
            };
            const WaveLayer layers[] = {
                {240.0f, 3.2f, 0.0f, 1.00f, 0.55f, 2.2f}, // main line
                {170.0f, 4.1f, 1.8f, 0.55f, 0.28f, 1.5f}, // quick shimmer
                {360.0f, 1.7f, 3.4f, 0.80f, 0.16f, 1.2f}, // slow deep swell
            };
            for (const WaveLayer &L : layers)
            {
                const float amp = wave_amp * L.amp;
                fdl->PathClear();
                for (int i = 0; i <= N; ++i)
                {
                    const float fx = (float)i / (float)N;
                    // Fade the swell toward both ends so it feels anchored.
                    const float edge_fade = 0.55f + 0.45f * std::sin(fx * 3.14159265f);
                    const float y = mid_y + wave_y(fx, L.wl, L.speed, L.phase) * amp * edge_fade;
                    fdl->PathLineTo(ImVec2(wp.x + ws.x * fx, y));
                }
                fdl->PathStroke(ui_accent_u32(L.alpha * s_hover_amt), 0, L.thickness * m.layout_scale);
            }
        }

        if (!bar_hidden && !popup_open && have_dur)
            ui_seek_draw_chapter_markers(fdl, timeline, wp.x, ws.x, (double)edge_dur,
                                         edge_mid_y, edge_h, 1.0f, edge_pos,
                                         edge_hover_info.time, show_preview, true,
                                         chapter_wave_y);
        if (show_preview)
            ui_seek_draw_hover_indicator(fdl, edge_hover_info.x,
                                         chapter_wave_y(edge_hover_info.x), 1.0f);

        if (!bar_hidden && !popup_open && s_knob_r > 0.25f)
        {
            const ImVec2 knob_c(wp.x + ws.x * display_frac, wp.y + edge_h * 0.5f);
            // Halo fades in as the knob grows past its resting size.
            const float halo_a = std::clamp((s_knob_r / (7.0f * m.layout_scale) - 0.5f) * 0.9f,
                                            0.0f, 0.45f);
            if (halo_a > 0.004f)
                fdl->AddCircleFilled(knob_c, s_knob_r * 2.1f, ui_accent_u32(halo_a), 24);
            // Solid core, outlined so it stays crisp over the fill.
            fdl->AddCircleFilled(knob_c, s_knob_r, ui_accent_u32(), 24);
            fdl->AddCircle(knob_c, s_knob_r, ui_with_alpha(ui_col(ui_c().bg), 0.55f), 24, 1.2f);
        }
        else if (!have_dur)
            s_knob_frac = -1.0f; // re-snap position on the next track

        if (show_preview)
            ui_seek_draw_tooltip(fdl, timeline, edge_hover_info.time, edge_dur,
                                 edge_hover_info.x, wp.y, 1.0f);

        // Keep the loop at full rate while anything here moves: the wave
        // undulates, the springs are mid-flight, or the hover weight eases.
        // Low power keeps the seek bar at the slow cadence unless a real
        // input event is driving it (the loop already grants a short fast
        // window for drags/clicks).
        if (!power::low_power() &&
            (animate_spring || wave_amp > 0.15f ||
             std::fabs(s_knob_vel) > 0.002f ||
             std::fabs(s_knob_rvel) > 0.05f ||
             std::fabs((interacting ? 1.0f : 0.0f) - s_hover_amt) > 0.01f))
            ui_anim_request();
    }

    static bool s_transition_init = false;
    static std::string s_last_track_id;
    static std::string s_cur_title, s_cur_artist, s_cur_thumb;
    static std::string s_old_title, s_old_artist, s_old_thumb;
    static double s_change_time = -1000.0;
    static float s_flash_timer = 0.0f;
    static float s_pulse = 0.0f;
    constexpr float kFlashDuration = 0.6f;

    const double now_time = ImGui::GetTime();
    if (!s_transition_init)
    {
        s_transition_init = true;
        s_last_track_id = state.current_track_id;
        s_cur_title = state.current_title;
        s_cur_artist = state.current_artist;
        s_cur_thumb = state.current_thumbnail_url;
    }
    else if (state.current_track_id != s_last_track_id)
    {
        // During a crossfade, hold the outgoing metadata until the midpoint,
        // then use the exact same quick hand-off as a manual track click.
        const bool wait_for_mid =
            state.crossfade_active && state.crossfade_progress < 0.5f;
        if (!wait_for_mid)
        {
            s_old_title = s_cur_title;
            s_old_artist = s_cur_artist;
            s_old_thumb = s_cur_thumb;
            s_last_track_id = state.current_track_id;
            s_cur_title = state.current_title;
            s_cur_artist = state.current_artist;
            s_cur_thumb = state.current_thumbnail_url;
            s_change_time = now_time;
            s_flash_timer = ui_animations_enabled() ? kFlashDuration : 0.0f;
            s_pulse = ui_animations_enabled() ? 1.0f : 0.0f;
        }
    }
    else
    {
        // Metadata can arrive asynchronously after the id changes; follow it.
        s_cur_title = state.current_title;
        s_cur_artist = state.current_artist;
        s_cur_thumb = state.current_thumbnail_url;
    }
    if (s_flash_timer > 0.0f)
        s_flash_timer = std::max(0.0f, s_flash_timer - io.DeltaTime);
    if (s_pulse > 0.0f)
    {
        const float pulse_dur = std::max(0.001f, ui_anim_duration(0.5f));
        s_pulse = std::max(0.0f, s_pulse - io.DeltaTime / pulse_dur);
        ui_anim_request();
    }

    float in_t = 1.0f;
    float out_t = 0.0f;
    if (ui_animations_enabled())
    {
        const float in_dur = std::max(0.001f, ui_anim_duration(0.24f));
        const float out_dur = std::max(0.001f, ui_anim_duration(0.17f));
        in_t = ui_anim_ease_out((float)((now_time - s_change_time) / in_dur));
        out_t = 1.0f - ui_anim_ease_out((float)((now_time - s_change_time) / out_dur));

        if (in_t < 1.0f || out_t > 0.0f)
            ui_anim_request();
    }

    const float side_pad = m.content_pad;
    const float art = std::min(64.0f * m.layout_scale * ui_elem("bottom_art", 1.0f),
                               bar_h - m.space_4 * 2.0f);
    const float art_y = (bar_h - art) * 0.5f;

    ImGui::SetCursorPos(ImVec2(side_pad, art_y));
    const ImVec2 art_min = ImGui::GetCursorScreenPos();
    const ImVec2 art_max(art_min.x + art, art_min.y + art);

    // The artwork doubles as the immersive-view toggle (same gesture as the
    // docked lyrics panel).
    ImGui::SetCursorScreenPos(art_min);
    ImGui::InvisibleButton("##bottom_cover", ImVec2(art, art));
    const bool cover_hovered = ImGui::IsItemHovered() && !state.current_track_id.empty();
    if (cover_hovered)
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Open full-screen immersive lyrics");
    }
    if (ImGui::IsItemClicked() && !state.current_track_id.empty())
        ui_toggle_immersive_lyrics(state);

    // Subtle album-tinted micro-bloom behind the mini cover art
    if (!s_cur_thumb.empty())
    {
        const ImVec2 mc((art_min.x + art_max.x) * 0.5f, (art_min.y + art_max.y) * 0.5f);
        dl->AddCircleFilled(mc, art * 0.72f, ui_accent_u32(cover_hovered ? 0.16f : 0.09f), 28);
    }

    const float art_r = std::max(m.radius_sm, 8.0f * m.layout_scale);
    auto draw_cover = [&](const std::string &url, float alpha, float y_offset)
    {
        if (alpha <= 0.001f)
            return;
        const ImVec2 pmin(art_min.x, art_min.y + y_offset);
        const ImVec2 pmax(art_max.x, art_max.y + y_offset);
        TextureInfo ti = url.empty() ? TextureInfo{}
                                     : texture_info(texture_highres_url(url));
        if (ti.id == 0 && !url.empty())
            ti = texture_info(url);
        if (ti.id)
        {
            float u0, v0, u1, v1;
            cover_uv(ti, art, art, u0, v0, u1, v1);
            const float fade = ui_anim_texture_alpha(url);
            dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, pmin, pmax,
                                ImVec2(u0, v0), ImVec2(u1, v1),
                                IM_COL32(255, 255, 255, (int)(255.0f * alpha * fade)), art_r);
            // Crisp 1px specular glass rim so dark album art never melts into dark bar
            dl->AddRect(pmin, pmax,
                        ui_with_alpha(cover_hovered ? ui_accent_text_u32() : ui_overlay_u32(1.0f),
                                      (cover_hovered ? 0.48f : 0.14f) * alpha * fade),
                        art_r, 0, 1.0f);
        }
        else
        {
            dl->AddRectFilled(pmin, pmax, ui_with_alpha(ui_col(ui_c().surface_hover), alpha), art_r);
            ui_draw_icon(dl, UiIcon::Album,
                         ImVec2((pmin.x + pmax.x) * 0.5f, (pmin.y + pmax.y) * 0.5f),
                         art * 0.30f, ui_with_alpha(ui_text_muted_u32(), alpha), 1.4f);
        }
    };

    draw_cover(s_old_thumb, out_t, -(1.0f - out_t) * ui_px(4.0f));
    draw_cover(s_cur_thumb, in_t, (1.0f - in_t) * ui_px(6.0f));
    if (cover_hovered && !state.loading)
    {
        dl->AddRectFilled(art_min, art_max, IM_COL32(0, 0, 0, 118), art_r);
        ui_draw_icon(dl, UiIcon::Expand,
                     ImVec2((art_min.x + art_max.x) * 0.5f, (art_min.y + art_max.y) * 0.5f),
                     art * 0.34f, IM_COL32(255, 255, 255, 240), 1.7f);
    }

    if (state.loading)
    {
        dl->AddRectFilled(art_min, art_max, IM_COL32(0, 0, 0, 155), m.radius_sm);
        const ImVec2 c((art_min.x + art_max.x) * 0.5f, (art_min.y + art_max.y) * 0.5f);
        const float radius = art * 0.16f;
        const float start_angle = (float)ImGui::GetTime() * 4.0f;
        const float arc_len = kTau * 0.72f;
        dl->PathClear();
        for (int i = 0; i <= 28; ++i)
        {
            float a = start_angle + arc_len * ((float)i / 28.0f);
            dl->PathLineTo(ImVec2(c.x + cosf(a) * radius, c.y + sinf(a) * radius));
        }
        dl->PathStroke(IM_COL32(255, 255, 255, 225), 0, 2.0f);
    }
    if (s_flash_timer > 0.0f)
        dl->AddRect(art_min, art_max, ui_accent_u32(s_flash_timer / kFlashDuration * 0.9f), m.radius_sm, 0, 2.0f);

    const float center_w = std::min(500.0f * m.layout_scale, bar_w * 0.40f);
    const float center_x = (bar_w - center_w) * 0.5f;
    const float info_x = art_max.x + m.space_3;
    const float info_w = std::max(0.0f, center_x - info_x - m.space_4);

    std::string title = state.loading ? "Loading..." : s_cur_title;
    if (title.empty())
        title = "Nothing playing";
    const float title_base = 21.0f;
    const float artist_base = 17.0f;
    const float title_line = title_base * m.text_scale * 1.25f;
    const float artist_line = artist_base * m.text_scale * 1.25f;
    const float text_block = title_line + m.space_1 + artist_line;
    const float text_y = (bar_h - text_block) * 0.5f;
    // The displayed row can be the outgoing track during the first half of a
    // crossfade. Keep the heart/link hit-boxes bound to what is actually on
    // screen instead of the already-published incoming metadata.
    Track display_track;
    if (state.crossfade_active && state.crossfade_progress < 0.5f &&
        !state.crossfade_from_track.id.empty())
    {
        display_track = state.crossfade_from_track;
    }
    else
    {
        display_track.id = s_last_track_id;
        display_track.title = s_cur_title;
        display_track.artist = s_cur_artist;
        display_track.thumbnail_url = s_cur_thumb;
        display_track.url = state.current_track_url;
        display_track.album_id = state.current_album_id;
        display_track.artist_id = state.current_artist_id;
    }
    const bool liked = !display_track.id.empty() && is_track_liked(state, display_track.id);
    const float heart_size = m.control_h;
    const bool show_heart = info_w - heart_size - m.space_2 >= 110.0f;
    const float text_limit = std::max(0.0f, info_w - (show_heart ? heart_size + m.space_2 : 0.0f));
    std::string title_draw = ui_ellipsize(g_ui_fonts.medium, title_base, title, text_limit);
    std::string artist_draw = ui_ellipsize(g_ui_fonts.body, artist_base, s_cur_artist, text_limit);
    const float title_w = ui_measure_width(g_ui_fonts.medium, title_base, title_draw);
    const float artist_w = ui_measure_width(g_ui_fonts.body, artist_base, artist_draw);
    const float text_w = std::max(title_w, artist_w);
    if (info_w > 70.0f)
    {
        const float new_dy = (1.0f - in_t) * ui_px(6.0f);
        const float old_dy = -(1.0f - out_t) * ui_px(4.0f);

        if (out_t > 0.001f && (!s_old_title.empty() || !s_old_artist.empty()))
        {
            std::string old_title = ui_ellipsize(g_ui_fonts.medium, title_base,
                                                 s_old_title.empty() ? "Unknown Title" : s_old_title,
                                                 text_limit);
            std::string old_artist = ui_ellipsize(g_ui_fonts.body, artist_base, s_old_artist, text_limit);
            dl->AddText(g_ui_fonts.medium, title_base * m.text_scale,
                        ImVec2(info_x, wp.y + text_y + old_dy),
                        ui_with_alpha(ui_text_u32(), out_t), old_title.c_str());
            dl->AddText(g_ui_fonts.body, artist_base * m.text_scale,
                        ImVec2(info_x, wp.y + text_y + title_line + m.space_1 + old_dy),
                        ui_with_alpha(ui_text_dim_u32(), out_t), old_artist.c_str());
        }

        // Clickable track title / artist. The hit-boxes are submitted before
        // the text so the hover underline can be drawn over them.
        const float title_y = wp.y + text_y + new_dy;
        const float artist_y = wp.y + text_y + title_line + m.space_1 + new_dy;
        ImGui::SetCursorScreenPos(ImVec2(info_x, title_y));
        ImGui::InvisibleButton("##bottom_album_link", ImVec2(std::max(1.0f, title_w), title_line));
        const bool title_hovered = !display_track.id.empty() && ImGui::IsItemHovered();
        const bool title_clicked = title_hovered && ImGui::IsItemClicked();
        if (title_hovered)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::SetTooltip("Open album");
        }
        const std::vector<std::string> artist_names = split_artist_names(s_cur_artist);
        const bool multi_artist = artist_names.size() > 1;
        const float sep_w = ui_measure_width(g_ui_fonts.body, artist_base, ", ") +
                            4.0f * m.layout_scale;
        float names_w = 0.0f;
        for (size_t k = 0; k < artist_names.size(); ++k)
            names_w += ui_measure_width(g_ui_fonts.body, artist_base, artist_names[k]) +
                       (k + 1 < artist_names.size() ? sep_w : 0.0f);
        const bool artist_split = multi_artist && names_w <= text_limit;
        bool artist_hovered = false;
        bool artist_clicked = false;
        if (artist_split)
        {
            // Each credit is its own link, like the lyrics panel.
            float ax = info_x;
            std::vector<float> nw(artist_names.size());
            std::vector<bool> hov(artist_names.size(), false);
            std::vector<bool> clk(artist_names.size(), false);
            for (size_t k = 0; k < artist_names.size(); ++k)
            {
                nw[k] = ui_measure_width(g_ui_fonts.body, artist_base, artist_names[k]);
                ImGui::PushID((int)k);
                ImGui::SetCursorScreenPos(ImVec2(ax, artist_y));
                ImGui::InvisibleButton("##bottom_artist_part",
                                       ImVec2(std::max(1.0f, nw[k]), artist_line));
                hov[k] = ImGui::IsItemHovered();
                clk[k] = ImGui::IsItemClicked();
                if (hov[k])
                {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::SetTooltip("Open artist");
                }
                ImGui::PopID();
                ax += nw[k] + (k + 1 < artist_names.size() ? sep_w : 0.0f);
            }
            ax = info_x;
            for (size_t k = 0; k < artist_names.size(); ++k)
            {
                const std::string label =
                    artist_names[k] + (k + 1 < artist_names.size() ? "," : "");
                dl->AddText(g_ui_fonts.body, artist_base * m.text_scale, ImVec2(ax, artist_y),
                            hov[k] ? ui_with_alpha(ui_accent_text_u32(), in_t)
                                   : ui_with_alpha(ui_text_dim_u32(), in_t),
                            label.c_str());
                if (hov[k])
                    dl->AddLine(ImVec2(ax, artist_y + artist_line - ui_px(1.0f)),
                                ImVec2(ax + nw[k], artist_y + artist_line - ui_px(1.0f)),
                                ui_with_alpha(ui_accent_text_u32(), in_t), ui_px(1.2f));
                if (clk[k])
                    open_artist_by_name(state, artist_names[k],
                                        k == 0 ? display_track.artist_id : std::string());
                ax += nw[k] + (k + 1 < artist_names.size() ? sep_w : 0.0f);
            }
            artist_hovered = false;
            artist_clicked = false;
        }
        else
        {
            ImGui::SetCursorScreenPos(ImVec2(info_x, artist_y));
            ImGui::InvisibleButton("##bottom_artist_link", ImVec2(std::max(1.0f, artist_w), artist_line));
            artist_hovered = !display_track.id.empty() &&
                             !display_track.artist.empty() && ImGui::IsItemHovered();
            artist_clicked = artist_hovered && ImGui::IsItemClicked();
            if (artist_hovered)
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip(multi_artist ? "Choose artist" : "Open artist");
            }
        }

        dl->AddText(g_ui_fonts.medium, title_base * m.text_scale,
                    ImVec2(info_x, title_y),
                    ui_with_alpha(ui_text_u32(), in_t), title_draw.c_str());
        if (!artist_split)
            dl->AddText(g_ui_fonts.body, artist_base * m.text_scale,
                        ImVec2(info_x, artist_y),
                        ui_with_alpha(ui_text_dim_u32(), in_t), artist_draw.c_str());

        if (title_hovered)
            dl->AddLine(ImVec2(info_x, title_y + title_line - ui_px(1.0f)),
                        ImVec2(info_x + title_w, title_y + title_line - ui_px(1.0f)),
                        ui_with_alpha(ui_accent_text_u32(), in_t), ui_px(1.2f));
        if (artist_hovered && !artist_split)
            dl->AddLine(ImVec2(info_x, artist_y + artist_line - ui_px(1.0f)),
                        ImVec2(info_x + artist_w, artist_y + artist_line - ui_px(1.0f)),
                        ui_with_alpha(ui_accent_text_u32(), in_t), ui_px(1.2f));

        if (title_clicked || artist_clicked)
        {
            if (title_clicked)
                open_album_from_track(state, display_track);
            else if (artist_names.size() > 1)
                ImGui::OpenPopup("##bottom_artist_pick");
            else
                open_artist_from_track(state, display_track);
        }
        ui_artist_picker_popup(state, "##bottom_artist_pick", artist_names,
                               display_track.artist_id);

        float heart_x = info_x + text_w + m.space_2;
        heart_x = std::min(heart_x, info_x + info_w - heart_size);
        if (show_heart)
        {
            const float block_center_y = wp.y + text_y + text_block * 0.5f + new_dy;
            ImGui::SetCursorScreenPos(
                ImVec2(heart_x, block_center_y - heart_size * 0.5f));
            if (ui_icon_button("##bottom_like", UiIcon::Heart, heart_size, liked, liked ? ui_accent_text_u32() : 0,
                               liked ? "Unlike" : "Like"))
            {
                toggle_like(state, display_track);
            }
        }
    }

    const float ctrl_scale = ui_elem("bottom_controls", 1.0f);
    const float transport_size = std::min(40.0f * m.layout_scale * ctrl_scale, bar_h * 0.50f);
    const float side_size = transport_size * 0.82f;
    const float gap = m.space_3;
    const float controls_w = side_size * 3.0f + transport_size + gap * 4.0f;
    const float row_h = transport_size;
    const float bar_scale = ui_elem("bottom_seekvol", 1.0f);
    const float seek_h = std::min(24.0f * m.layout_scale * bar_scale, bar_h * 0.28f);
    const float block_h = row_h + m.space_2 + seek_h;
    const float block_y = (bar_h - block_h) * 0.5f;
    const float controls_x = center_x + (center_w - controls_w) * 0.5f;

    ImGui::SetCursorScreenPos(ImVec2(controls_x, wp.y + block_y + (row_h - side_size) * 0.5f));
    if (ui_icon_button("##shuffle", UiIcon::Shuffle, side_size, state.settings.shuffle_enabled, 0,
                       state.settings.shuffle_enabled ? "Shuffle: on" : "Shuffle: off"))
    {
        state.settings.shuffle_enabled = !state.settings.shuffle_enabled;
        save_settings(state.settings);
    }

    const float prev_x = controls_x + side_size + gap;
    ImGui::SetCursorScreenPos(ImVec2(prev_x, wp.y + block_y + (row_h - side_size) * 0.5f));
    draw_round_control(state, "##prev", UiIcon::Prev, side_size, false, false, "Previous");
    ImGui::SetCursorScreenPos(ImVec2(prev_x + side_size + gap, wp.y + block_y));
    {
        // Subtle ambient accent halo behind the primary Play/Pause button
        const ImVec2 pc(prev_x + side_size + gap + transport_size * 0.5f,
                        wp.y + block_y + transport_size * 0.5f);
        dl->AddCircleFilled(pc, transport_size * 0.68f, ui_accent_u32(0.12f), 32);
    }
    draw_round_control(state, state.playing ? "##pause" : "##play", state.playing ? UiIcon::Pause : UiIcon::Play,
                       transport_size, true, false, state.playing ? "Pause" : "Play");
    if (s_pulse > 0.0f)
    {
        const ImVec2 pulse_c(prev_x + side_size + gap + transport_size * 0.5f,
                             wp.y + block_y + transport_size * 0.5f);
        const float r = transport_size * 0.5f + (1.0f - s_pulse) * ui_px(16.0f);
        dl->AddCircle(pulse_c, r, ui_accent_u32(s_pulse * s_pulse * 0.55f), 48, ui_px(2.0f));
        ui_anim_request();
    }
    const float next_x = prev_x + side_size + gap + transport_size + gap;
    ImGui::SetCursorScreenPos(ImVec2(next_x, wp.y + block_y + (row_h - side_size) * 0.5f));
    draw_round_control(state, "##next", UiIcon::Next, side_size, false, false, "Next");

    const UiIcon repeat_icon = state.settings.repeat_mode == 2 ? UiIcon::RepeatOne : UiIcon::Repeat;
    const char *repeat_tip = state.settings.repeat_mode == 0 ? "Repeat: off"
                            : state.settings.repeat_mode == 1 ? "Repeat: all"
                                                              : "Repeat: one";
    ImGui::SetCursorScreenPos(ImVec2(next_x + side_size + gap,
                                     wp.y + block_y + (row_h - side_size) * 0.5f));
    if (ui_icon_button("##repeat", repeat_icon, side_size, state.settings.repeat_mode != 0, 0, repeat_tip))
    {
        state.settings.repeat_mode = (state.settings.repeat_mode + 1) % 3;
        save_settings(state.settings);
    }

    // Cached observer values: a sync mpv round-trip here ran every frame.
    // -1 means "unknown" (no file / not started); the sync getter used to
    // return 0 there, so clamp to keep the slider identical.
    const bool fading = state.crossfade_active;
    const bool show_incoming = fading && state.crossfade_progress >= 0.5f;
    float current = show_incoming ? (float)state.crossfade_position
                                  : (float)player.cached_time_pos();
    float duration = show_incoming ? (float)state.crossfade_duration
                                   : (float)player.cached_duration();
    if (current < 0.0f)
        current = 0.0f;
    if (duration < 0.0f)
        duration = 0.0f;
    const bool have_duration = duration > 0.0f;
    const PlaybackTimeline seek_timeline =
        fading ? PlaybackTimeline{} : ui_playback_timeline(state, player);
    const float time_w = 44.0f * m.layout_scale;
    const float seek_bar_w = std::max(40.0f, center_w - time_w * 2.0f - m.space_2 * 2.0f);
    const float seek_y = block_y + row_h + m.space_2;
    float seek_value01 = have_duration ? current / duration : 0.0f;
    static float seek_target = -1.0f;

    dl->AddText(g_ui_fonts.body, 15.0f * m.text_scale,
                ImVec2(center_x, wp.y + seek_y + (seek_h - 15.0f * m.text_scale * 1.2f) * 0.5f),
                ui_text_muted_u32(), fmt_time((int)current).c_str());
    ImGui::SetCursorScreenPos(ImVec2(center_x + time_w + m.space_2, wp.y + seek_y));
    // Touchscreens: the in-bar seek slider is direct manipulation too. The
    // value follows the finger; draw_progress_bar commits the seek only when
    // the item is no longer active, i.e. on release.
    if (have_duration && !fading)
        ui_add_touch_drag_zone(center_x + time_w + m.space_2 - m.space_2,
                               wp.y + seek_y - m.space_2,
                               center_x + time_w + m.space_2 + seek_bar_w + m.space_2,
                               wp.y + seek_y + seek_h + m.space_2);
    ImGui::BeginDisabled(fading);
    const ImVec2 seek_origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##seek", ImVec2(seek_bar_w, seek_h));
    const bool seek_active = ImGui::IsItemActive();
    const bool seek_hovered = ImGui::IsItemHovered();
    bool seek_changed = false;
    if (seek_active && seek_bar_w > 0.0f)
    {
        float t = (io.MousePos.x - seek_origin.x) / seek_bar_w;
        t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        seek_value01 = t;
        seek_changed = true;
    }
    const float seek_track_h = (seek_hovered || seek_active) ? ui_px(4.5f) : ui_px(3.0f);
    const float seek_track_y = seek_origin.y + (seek_h - seek_track_h) * 0.5f;
    const float seek_center_y = seek_track_y + seek_track_h * 0.5f;
    const float seek_round = seek_track_h * 0.5f;
    if (seek_hovered || seek_active)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *seek_dl = ImGui::GetWindowDrawList();
    seek_dl->AddRectFilled(ImVec2(seek_origin.x, seek_track_y),
                           ImVec2(seek_origin.x + seek_bar_w, seek_track_y + seek_track_h),
                           ui_overlay_u32(0.14f), seek_round);
    ui_seek_draw_buffered_ranges(seek_dl, seek_timeline, seek_origin.x, seek_center_y,
                                 seek_bar_w, seek_track_h, 1.0f, seek_round);
    const float seek_fill_w =
        seek_bar_w * (seek_value01 < 0.0f ? 0.0f : (seek_value01 > 1.0f ? 1.0f : seek_value01));
    if (seek_fill_w > 0.5f)
        seek_dl->AddRectFilled(ImVec2(seek_origin.x, seek_track_y),
                               ImVec2(seek_origin.x + seek_fill_w, seek_track_y + seek_track_h),
                               ui_accent_u32(1.0f), seek_round);
    const bool seek_show_hover = have_duration && !fading && (seek_hovered || seek_active);
    const SeekHoverInfo seek_hover =
        seek_show_hover
            ? ui_seek_hover_info(seek_timeline, io.MousePos.x, seek_origin.x,
                                 seek_bar_w, (double)duration, seek_active,
                                 (double)seek_value01 * duration)
            : SeekHoverInfo{};
    if (have_duration && !fading)
        ui_seek_draw_chapter_markers(seek_dl, seek_timeline, seek_origin.x,
                                     seek_bar_w, (double)duration, seek_center_y,
                                     seek_track_h, 1.0f, current, seek_hover.time,
                                     seek_show_hover, false);
    if (seek_show_hover)
        ui_seek_draw_hover_indicator(seek_dl, seek_hover.x, seek_center_y, 1.0f);
    if (seek_hovered || seek_active)
    {
        const float kr = seek_active ? ui_px(5.6f) : ui_px(4.8f);
        const ImVec2 kc(seek_origin.x + seek_fill_w, seek_center_y);
        seek_dl->AddCircleFilled(ImVec2(kc.x, kc.y + ui_px(1.0f)), kr + 1.0f,
                                 IM_COL32(0, 0, 0, ui_theme_is_light() ? 34 : 80), 20);
        seek_dl->AddCircleFilled(kc, kr, IM_COL32(250, 250, 252, 250), 20);
        seek_dl->AddCircle(kc, kr, ui_accent_u32(1.0f), 20, ui_px(1.4f));
    }
    ImGui::EndDisabled();
    if (seek_show_hover)
        ui_seek_draw_tooltip(ImGui::GetForegroundDrawList(), seek_timeline,
                             seek_hover.time, duration, seek_hover.x, seek_origin.y,
                             1.0f);
    if (seek_changed && have_duration && !fading)
    {
        seek_target = seek_value01 * duration;
        current = seek_target;
    }
    if (fading)
    {
        // The displayed track lives on the incoming helper player; seeking it
        // here would target the outgoing player instead.
        seek_target = -1.0f;
    }
    else if (have_duration && !ImGui::IsItemActive() && seek_target >= 0.0f)
    {
        player.seek(seek_target);
        seek_target = -1.0f;
    }
    else if (!have_duration)
    {
        seek_target = -1.0f;
    }
    dl->AddText(g_ui_fonts.body, 15.0f * m.text_scale,
                ImVec2(center_x + center_w - time_w, wp.y + seek_y + (seek_h - 15.0f * m.text_scale * 1.2f) * 0.5f),
                ui_text_muted_u32(), have_duration ? fmt_time((int)duration).c_str() : "--:--");

    const bool lyrics_setting = state.settings.lyrics_panel_open;
    const bool lyrics_open = lyrics_setting && l.lyrics_open;

    // Right-hand cluster: three core view shortcuts, the volume slider and a
    // compact overflow menu for utilities (sleep timer, video, playback speed,
    // theme). Grouping them this way gives the slider far more breathing room
    // and keeps the primary transport controls visually dominant.
    const float right_edge = bar_w - side_pad;
    const float icon_gap = m.space_2;
    const float group_gap = m.space_3;
    constexpr int kViewIcons = 3; // queue, lyrics panel, immersive lyrics
    float icon_size = std::min(m.control_h * ctrl_scale, bar_h * 0.52f);
    const float vol_icon = 20.0f * m.layout_scale;
    const float min_bar = 48.0f * m.layout_scale;
    const float desired_bar = 240.0f * m.layout_scale * bar_scale;
    const float right_min_x = center_x + center_w + m.space_3;
    const float right_avail = std::max(0.0f, right_edge - right_min_x);
    auto cluster_fixed = [&](float isz)
    {
        const float views_w = isz * (float)kViewIcons + icon_gap * (float)(kViewIcons - 1);
        return views_w + group_gap + vol_icon + icon_gap + group_gap + isz;
    };
    while (icon_size > 10.0f * m.layout_scale &&
           cluster_fixed(icon_size) + min_bar > right_avail)
        icon_size = std::max(10.0f * m.layout_scale, icon_size - 0.5f * m.layout_scale);
    const float fixed_w = cluster_fixed(icon_size);
    const bool show_volume = right_avail >= fixed_w + min_bar;
    const float vol_bar_w =
        show_volume ? std::clamp(right_avail - fixed_w, min_bar, desired_bar) : 0.0f;
    const float total_w = show_volume ? fixed_w + vol_bar_w
                                      : icon_size * (float)(kViewIcons + 1) +
                                            icon_gap * (float)kViewIcons;
    const float cluster_x = std::max(right_min_x, right_edge - total_w);

    float queue_x = cluster_x;
    float lyrics_x = queue_x + icon_size + icon_gap;
    float immersive_x = lyrics_x + icon_size + icon_gap;
    float vol_x = 0.0f;
    float slider_x = 0.0f;
    float more_x = immersive_x + icon_size + group_gap;
    if (show_volume)
    {
        const float views_w = icon_size * (float)kViewIcons +
                              icon_gap * (float)(kViewIcons - 1);
        vol_x = cluster_x + views_w + group_gap;
        slider_x = vol_x + vol_icon + icon_gap;
        more_x = cluster_x + total_w - icon_size;
    }
    const float icon_y = wp.y + (bar_h - icon_size) * 0.5f;

    ImGui::SetCursorScreenPos(ImVec2(queue_x, icon_y));
    const bool queue_active = state.current_tab == Tab::Queue;
    if (ui_icon_button("##queue_toggle", UiIcon::Queue, icon_size, queue_active, 0, "Up next"))
    {
        if (state.current_tab != Tab::Queue)
            ui_activate_tab(state, Tab::Queue);
    }

    ImGui::SetCursorScreenPos(ImVec2(lyrics_x, icon_y));
    if (ui_icon_button("##lyrics_toggle", UiIcon::Lyrics, icon_size, lyrics_open, 0, "Lyrics"))
    {
        state.settings.lyrics_panel_open = !lyrics_setting;
        save_settings(state.settings);
        if (state.settings.lyrics_panel_open)
        {
            state.lyrics_requested_id = state.current_track_id;
            state.lyrics_refresh_requested = true;
        }
    }

    // Full-screen, effects-driven lyrics. Always visible; when the current
    // (or outgoing, mid-crossfade) track has no usable lyrics yet, open the
    // normal panel so its loading / none / error state explains why.
    ImGui::SetCursorScreenPos(ImVec2(immersive_x, icon_y));
    const std::string immersive_tip =
        state.lyrics_immersive ? "Exit full-screen lyrics (" + shortcut_label("immersive_lyrics") + ")"
                               : "Full-screen lyrics (" + shortcut_label("immersive_lyrics") + ")";
    if (ui_icon_button("##lyrics_immersive", UiIcon::Expand, icon_size,
                       state.lyrics_immersive, 0, immersive_tip.c_str()))
        ui_toggle_immersive_lyrics(state);

    const int vol = state.crossfade_active
                        ? state.crossfade_user_volume
                        : (int)player.get_property_double("volume");
    float vol_value01 = vol / 100.0f;
    if (show_volume)
    {
        const float bar_x = slider_x;
        const float vol_y = wp.y + (bar_h - seek_h) * 0.5f;
        ui_draw_icon(dl, UiIcon::Volume, ImVec2(vol_x + vol_icon * 0.5f, wp.y + bar_h * 0.5f),
                     vol_icon, ui_text_muted_u32(), 1.5f);

        // Touchscreens: let a finger that lands here drive the slider instead
        // of scrolling the page. The band is taller than the 24 px track so a
        // finger can grab it reliably. Appends to the seek zones above.
        const float touch_pad = m.space_3;
        ui_add_touch_drag_zone(vol_x - m.space_1, vol_y - touch_pad,
                               bar_x + vol_bar_w + m.space_1,
                               vol_y + seek_h + touch_pad);

        // Wheel / two-finger scroll over the slider nudges the volume. Fractional
        // touchpad deltas accumulate so slow scrolls still move.
        const ImVec2 wheel_min(vol_x, vol_y - m.space_2);
        const ImVec2 wheel_max(bar_x + vol_bar_w, vol_y + seek_h + m.space_2);
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(wheel_min, wheel_max) &&
            io.MouseWheel != 0.0f)
        {
            s_vol_wheel_accum += io.MouseWheel * tunable("playback.volume_wheel_step");
            const int step = (int)s_vol_wheel_accum;
            if (step != 0)
            {
                s_vol_wheel_accum -= (float)step;
                state.volume_request = std::clamp(vol + step, 0, 100);
            }
        }
        else
            s_vol_wheel_accum = 0.0f;

        ImGui::SetCursorScreenPos(ImVec2(bar_x, vol_y));
        if (draw_progress_bar("##volume", &vol_value01, vol_bar_w, seek_h,
                              ui_accent_u32(1.0f), ui_overlay_u32(0.14f),
                              [&](float t) { return std::to_string((int)(t * 100.0f)) + "%"; }))
        {
            // Let the main loop apply it so a fade updates both players and
            // the user's target volume, not just the outgoing one.
            state.volume_request = (int)(vol_value01 * 100.0f);
        }
    }

    // Overflow utilities: everything secondary lives behind one quiet button,
    // keeping the cluster uncluttered. The button tints while any mode in the
    // menu is active (sleep timer armed, video playing, or non-1x speed).
    const bool sleep_active = state.sleep_armed || state.sleep_at_end_of_track;
    const bool video_on = state.video_active || state.video_loading.load();
    const bool speed_active = std::fabs(state.settings.playback_speed - 1.0f) > 0.01f;
    const bool more_active = sleep_active || video_on || speed_active || state.settings.echo_enabled;
    ImGui::SetCursorScreenPos(ImVec2(more_x, icon_y));
    if (ui_icon_button("##bottom_more", UiIcon::More, icon_size, more_active, 0, "More"))
        ImGui::OpenPopup("##bottom_more_popup");
    if (ImGui::BeginPopup("##bottom_more_popup"))
    {
        if (ImGui::MenuItem(video_on ? "Back to audio" : "Watch video", nullptr, video_on))
            state.video_toggle_requested = true;

        if (ImGui::MenuItem("Echo", nullptr, state.settings.echo_enabled))
        {
            state.settings.echo_enabled = !state.settings.echo_enabled;
            save_settings(state.settings);
            state.repaint_requested = true;
        }

        if (ImGui::BeginMenu("Sleep timer"))
        {
            const bool armed = state.sleep_armed || state.sleep_at_end_of_track;
            if (ImGui::MenuItem("Off", nullptr, !armed) && armed)
            {
                state.sleep_armed = false;
                state.sleep_at_end_of_track = false;
                state.sleep_fade_started = false;
                if (state.sleep_volume_restore >= 0)
                    player.set_volume(state.sleep_volume_restore);
                state.sleep_volume_restore = -1;
            }
            if (ImGui::MenuItem("End of track", nullptr, state.sleep_at_end_of_track))
            {
                state.sleep_at_end_of_track = true;
                state.sleep_armed = false;
            }
            ImGui::Separator();
            const int minute_choices[] = {15, 30, 45, 60, 90};
            for (int minutes : minute_choices)
            {
                char label[24];
                snprintf(label, sizeof(label), "%d min", minutes);
                const long long remain =
                    std::chrono::duration_cast<std::chrono::seconds>(
                        state.sleep_deadline - std::chrono::steady_clock::now())
                        .count();
                const bool selected = state.sleep_armed && remain <= minutes * 60 &&
                                      remain > (minutes - 15) * 60;
                if (ImGui::MenuItem(label, nullptr, selected))
                {
                    state.sleep_armed = true;
                    state.sleep_at_end_of_track = false;
                    state.sleep_fade_started = false;
                    state.sleep_deadline = std::chrono::steady_clock::now() +
                                           std::chrono::minutes(minutes);
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Playback speed"))
        {
            const float speeds[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f};
            for (float sp : speeds)
            {
                char item[16];
                snprintf(item, sizeof(item), "%.2gx", (double)sp);
                if (ImGui::MenuItem(item, nullptr,
                                    std::fabs(state.settings.playback_speed - sp) < 0.01f))
                {
                    state.settings.playback_speed = sp;
                    save_settings(state.settings);
                }
            }
            ImGui::EndMenu();
        }

        ImGui::Separator();
        if (ImGui::MenuItem(state.settings.day_mode ? "Night mode" : "Day mode"))
        {
            state.settings.day_mode = !state.settings.day_mode;
            save_settings(state.settings);
            state.repaint_requested = true;
        }
        ImGui::EndPopup();
    }

    // Right-click anywhere over the now-playing block for the same actions
    // as a track row (like, queue, add to playlist, album/artist, radio).
    if (!display_track.id.empty() && ImGui::IsWindowHovered() &&
        ImGui::IsMouseHoveringRect(ImVec2(wp.x, wp.y),
                                   ImVec2(info_x + info_w, wp.y + bar_h)) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        ImGui::OpenPopup("TrackContextMenu");
    ui_track_context_menu(state, display_track, false);

    ImGui::End();
}
