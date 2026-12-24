#include "ui.h"
#include "ui_audio_reactive.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_layout.h"
#include "ui_seek.h"
#include "ui_theme.h"
#include "lyrics_clock.h"
#include "mpvplayer.h"
#include "texture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

// ----------------------------------------------------------------------
// Full-window lyrics takeover
//
// Entered from the bottom-bar expand button. The docked panel stays the
// everyday view; this is the performance view: one huge active line held at a
// fixed focal point, one or two faint upcoming lines below it, and a small
// pulse on every line change.
//
// Line activation stays timestamp-driven. Rows whose intervals overlap are
// grouped as simultaneous singers, so every row in that group gets the accent
// sweep and glow together. Each group change fires a decaying glow envelope;
// the horizontal energy ribbon lands on its NOW boundary at that same moment,
// while live bass/guitar/treble levels only colour and thicken it.
//
// Motion is entirely optional. With animations off the view becomes a static,
// centred reading layout: no entrance, no pulse, no auto-scroll.
//
// The whole view is a modal popup, following draw_party_fullscreen(), so it
// covers and blocks every window underneath without changing the OS window
// state. Esc is handled in the main loop (app.cpp) like the other takeovers.
// ----------------------------------------------------------------------

namespace
{
// Immersive Lyrics is a viewport-proportional full-screen stage with its own
// dedicated `lyrics_immersive_scale` control. Use a dedicated `imm_px()` helper
// so Settings UI scale / layout scale changes never distort its dock, cover,
// toolbar, or energy circle.
inline float imm_px(float v) { return v; }

const float kChromeIdle = 2.5f;    // seconds before the chrome hides
const float kPulseDecay = 3.6f;    // higher = snappier pulse
const float kLineEnter = 0.42f;    // active-line entrance duration
const float kViewEnter = 0.45f;    // whole-view fade-in
const float kViewExit = 0.30f;     // fade back to the app on close
const double kSwitchDur = 0.80;    // column-to-column cover hand-off
const double kCenterLeft = 0.26;   // centred card returns to the column
const double kCenterUp = 0.46;     // then leaves upward
const double kCenterIn = 0.52;     // then the next cover rises in
const double kLyricReveal = 0.34;  // one lyric line's fade/rise
const double kLyricStagger = 0.05; // delay between consecutive lines
const int kWaveLayers = 5;         // main carrier + four quiet echoes

// Progressive lyric highlight tuning (fullscreen).
constexpr float kSweepFeatherScale = 1.4f; // feather = clamp(font * this, 26..44px)
constexpr float kSweepSmoothTauSec = 0.030f; // sweep chase tau (25-40 ms)
constexpr float kActiveWordLiftPx = 1.9f;    // active word buoyancy (1.5-2.2 px)
constexpr float kLineSettleSec = 0.30f;      // active -> past line settle (250-350 ms)

float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

float ease_out(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return 1.0f - (1.0f - t) * (1.0f - t);
}

// Smooth acceleration and deceleration for the song hand-off. A linear or
// ease-out travel over a full screen height reads as a mechanical scroll;
// this cubic gives the cover weight at both ends.
float ease_in_out(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return t < 0.5f ? 4.0f * t * t * t
                    : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
}

float smooth_unit(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The intro/gap loader is one progress ring. This is its diameter; the same
// depth is reserved in the lyric pocket so the ring never touches the text.
float energy_band_height(float size)
{
    return clampf(size * 1.55f, imm_px(52.0f), imm_px(92.0f));
}

// Instrumental placeholder rows ("♪", "[Music]", "[Instrumental]", ...) are
// treated as blank by the renderer as well as the energy loader so they never
// show up as bogus lyric verses.
bool is_blank_lyric(const std::string &s);

std::string trim_line(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r'))
        --b;
    return s.substr(a, b - a);
}

float measure(ImFont *font, float size, const std::string &text)
{
    if (!font || text.empty())
        return 0.0f;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str(),
                               text.c_str() + text.size()).x;
}

struct TextRow
{
    std::string text;
    float width = 0.0f;
};

struct TextLayout
{
    std::vector<TextRow> rows;
    float size = 0.0f;
    float line_h = 0.0f;
    float height = 0.0f;
};

// Advance one UTF-8 code point (never split a continuation byte when forcing
// progress after a wrap failure).
const char *next_cp(const char *p, const char *end)
{
    if (p >= end)
        return end;
    ++p;
    while (p < end && (((unsigned char)*p) & 0xC0) == 0x80)
        ++p;
    return p;
}

std::vector<std::string> paragraphs(const std::string &text)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i)
    {
        if (i == text.size() || text[i] == '\n')
        {
            out.push_back(trim_line(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (out.empty())
        out.push_back(std::string());
    return out;
}

std::vector<TextRow> wrap_paragraph(ImFont *font, float size, const std::string &para,
                                    float max_w)
{
    std::vector<TextRow> rows;
    const char *begin = para.c_str();
    const char *end = begin + para.size();
    const char *p = begin;
    if (max_w < 1.0f)
        max_w = 1.0f;

    while (p < end)
    {
        const char *e = font->CalcWordWrapPosition(size, p, end, max_w);
        if (e <= p)
            e = next_cp(p, end);
        const char *row_end = e;
        while (row_end > p && (row_end[-1] == ' ' || row_end[-1] == '\t'))
            --row_end;
        if (row_end > p)
            rows.push_back({std::string(p, row_end), 0.0f});
        p = e;
        while (p < end && (*p == ' ' || *p == '\t'))
            ++p;
    }

    if (rows.empty())
        rows.push_back({std::string(), 0.0f});

    for (TextRow &r : rows)
        r.width = measure(font, size, r.text);
    return rows;
}

// Shrink a line from `preferred` down to `floor` until its widest paragraph
// fits, then wrap whatever is left. This is the "shrink, then wrap" rule for
// long lyric lines.
TextLayout layout_text(ImFont *font, const std::string &text, float max_w,
                       float preferred, float floor)
{
    TextLayout out;
    if (!font)
        return out;
    if (floor > preferred)
        floor = preferred;

    std::vector<std::string> paras = paragraphs(text);
    float best = 0.0f;
    for (const std::string &p : paras)
        best = std::max(best, measure(font, preferred, p));

    float size = preferred;
    if (best > max_w)
    {
        const float step = std::max(1.0f, preferred * 0.035f);
        while (size > floor)
        {
            best = 0.0f;
            for (const std::string &p : paras)
                best = std::max(best, measure(font, size, p));
            if (best <= max_w)
                break;
            size = std::max(floor, size - step);
            if (size == floor)
            {
                best = 0.0f;
                for (const std::string &p : paras)
                    best = std::max(best, measure(font, size, p));
                break;
            }
        }
    }

    out.size = size;
    out.line_h = size * 1.26f;
    for (const std::string &p : paras)
    {
        std::vector<TextRow> rows = wrap_paragraph(font, size, p, max_w);
        out.rows.insert(out.rows.end(), rows.begin(), rows.end());
    }
    if (out.rows.empty())
        out.rows.push_back({std::string(), 0.0f});
    out.height = out.rows.size() * out.line_h;
    return out;
}

// Line-synced lyrics from LRCLIB/YouTube often put a whole sentence on one
// row. Long rows force the shared font size down and read badly at focal
// scale, so display them as two short verses split at the comma/semicolon
// nearest the middle. Word-timed lines are left alone: their per-word sweep
// is laid out as one row.
std::vector<std::string> display_verses(const std::string &text)
{
    return split_lyric_display(text);
}

TextLayout layout_display(ImFont *font, const std::vector<std::string> &verses,
                          float max_w, float size)
{
    TextLayout out;
    out.size = size;
    out.line_h = size * 1.26f;
    for (const std::string &verse : verses)
    {
        std::vector<TextRow> rows = wrap_paragraph(font, size, verse, max_w);
        out.rows.insert(out.rows.end(), rows.begin(), rows.end());
    }
    if (out.rows.empty())
        out.rows.push_back({std::string(), 0.0f});
    out.height = out.rows.size() * out.line_h;
    return out;
}

TextLayout lyric_line_layout(const Lyrics &lx, int i, ImFont *font, float max_w,
                             float size)
{
    if (i < 0 || i >= (int)lx.lines.size())
        return TextLayout{};
    const bool word_line =
        i < (int)lx.rich.size() && !lx.rich[(std::size_t)i].words.empty();
    if (word_line)
        return layout_text(font, lx.lines[(std::size_t)i], max_w, size, size);
    return layout_display(font, display_verses(lx.lines[(std::size_t)i]), max_w,
                          size);
}

// One high-note "drop": a group of smooth concentric wavefronts that emerges
// from under the circle and travels to the edge of the takeover.
struct CircleRipple
{
    bool active = false;
    float age = 0.0f;
    float strength = 0.0f;
    float tone = 0.0f; // 0 = warm/instrument (album tint), 1 = bright/treble (accent)
};

constexpr int kCircleRipples = 12;
constexpr float kCircleRippleLife = 1.85f;

struct ImmersiveAnim
{
    std::string track;
    int active = -2;
    // All lyric rows currently being sung. More than one entry when a provider
    // gives two singers overlapping timestamps.
    std::vector<int> active_group;
    // Eased line index the view is centred on (continuous, not snapped).
    float scroll = -1.0f;
    float scroll_vel = 0.0f;
    // Manual wheel-scrub offset (in line units) with automatic snap-back.
    float manual_scroll_offset = 0.0f;
    double manual_scroll_until = -100.0;
    // Smoothly reserved vertical clearance below the active line for the
    // translation / romanization card so lines glide open without jumping.
    float trans_space_smooth = 0.0f;
    // Smooth per-line hover pill fade (avoids harsh 0->1 frame snaps).
    int hover_line = -1;
    float hover_alpha = 0.0f;
    // Zen / Focus mode transition (0 = split artwork + lyrics, 1 = pure cinema lyrics).
    float zen_t = 0.0f;
    // Inline minimalist confirmation badge when copying a lyric line.
    std::string copy_toast_text;
    double copy_toast_until = -100.0;
    // Smoothed 18-bar symmetric audio hairline spectrum below the cover art.
    float spec_bars[18] = {};
    // Per-line smoothed optical focus 0..1 (drives crisp scale without re-wrapping).
    std::vector<float> line_focus;
    double active_since = 0.0;
    double view_start = 0.0;
    double switch_start = -100.0;
    Track prev_display;
    Track current_display;
    // Translation card reveal: keyed by the text so a new line's translation
    // fades/slides in instead of popping under the new active line.
    std::string trans_key;
    double trans_since = 0.0;
    // Where the outgoing cover was when the song changed, and how it was
    // drawn, so it can slide away without jumping layouts mid-flight.
    float prev_cover_x = -1.0f;
    bool prev_cover_card = false;
    bool switch_from_center = false;
    bool switch_both_cards = false;
    // The incoming track is known (from the lyrics cache) to have no lyrics.
    // Used until the live payload confirms it, so the card does not briefly
    // flash as a column while the cache is loaded.
    bool switch_next_card = false;
    // Last drawn cover position/layout; captured when the song changes.
    float cover_x = -1.0f;
    bool cover_card = false;
    // Timed 0..1 blend from the cover column to the window centre. Only used
    // on split layouts; a track without lyrics settles in the centre.
    float cover_center = 0.0f;
    float center_goal = 0.0f;
    float center_from = 0.0f;
    double center_start = -100.0;
    float unsynced_scroll = 0.0f;
    float enter = 0.0f;
    float pulse = 0.0f;
    bool exiting = false;
    float exit = 0.0f;
    std::string prev_text;
    float prev_size = 0.0f;
    float last_size = 0.0f;
    double prev_since = -100.0;
    double last_input = 0.0;
    ImVec2 last_mouse = ImVec2(-1.0f, -1.0f);
    float chrome = 1.0f;
    bool chrome_init = false;
    // Intro/gap loading bar state. Keys are lyric-index based so a loader can
    // only run once per track, even after seeking backwards.
    std::vector<std::string> energy_done;
    std::string energy_active_key;
    double energy_hit_start = -100.0;
    // Eases the reserved lyric pocket back after the completion flash so the
    // rows settle instead of snapping when the loader vanishes.
    float energy_pocket = 0.0f;
    // Eased 0..1 visibility of the live ring/burst. Fades/scales the indicator
    // in and out when a gap starts/ends or when manual scrolling hides it.
    float energy_vis = 0.0f;
    std::uint64_t energy_seek_gen = 0;
    // Wave motion is integrated from playback time, never wall time, so it
    // freezes on pause/buffering/stop and follows the player's speed.
    double energy_phase = 0.0;
    double energy_drive = 0.55;
    double energy_last_pos = -1.0;
    float energy_held_rms = 0.0f;
    float energy_held_bass = 0.0f;
    float energy_held_mid = 0.0f;
    float energy_held_treble = 0.0f;
    float energy_held_instrument = 0.0f;
    // Slow per-track peak reference. Quiet guitar intros are compared against
    // this instead of an absolute level, so they do not look inert next to a
    // much louder, drum-heavy song.
    double energy_inst_ref = 0.18;
    float energy_held_density = 0.0f;
    float energy_held_beat = 0.0f;
    float energy_held_pluck = 0.0f;
    // Rendering-only state for the high-note water ripples. This never feeds
    // back into the timer; it only remembers recent drops and their ages.
    CircleRipple circle_ripples[kCircleRipples];
    int circle_ripple_next = 0;
    float circle_high_prev = 0.0f;
    float circle_high_cool = 0.0f;
    float circle_drop = 0.0f;
    float circle_pulse = 1.0f;
    bool circle_init = false;
    // Last on-screen placement of the live ring, so the completion burst can
    // explode exactly where the ring was instead of following the lyrics.
    ImVec2 circle_last_centre = ImVec2(0.0f, 0.0f);
    float circle_last_radius = 0.0f;
    bool circle_have_centre = false;
    // "NOW" completion burst: frozen centre, own clock.
    bool burst_active = false;
    double burst_id = -100.0;
    double burst_t0 = 0.0;
    ImVec2 burst_centre = ImVec2(0.0f, 0.0f);
    float burst_radius = 0.0f;
    float burst_seed = 0.0f;
};

// Tessellation that keeps a circle visually round at any size: roughly one
// segment per 5 px of circumference.
int circle_segs(float radius)
{
    const float circ = 6.2831853f * std::max(radius, 1.0f);
    return std::clamp((int)std::ceil(circ / imm_px(5.0f)), 48, 360);
}

// Soft radial bloom used to carry the app's album-colour backdrop into the
// takeover. Drawn as a vertex-coloured triangle fan so the falloff is
// interpolated per-pixel by the GPU rather than stacked as visible
// concentric rings: a shader-style gradient with a smooth (1 - t)^2 profile.
void soft_glow(ImDrawList *dl, ImVec2 centre, float radius, ImVec4 col,
               float peak, int rings = 8, int segs = 96)
{
    if (radius <= 0.5f || peak <= 0.0005f)
        return;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();

    const int vtx_count = 1 + (rings + 1) * segs;
    const int idx_count = segs * 3 + rings * segs * 6;
    dl->PrimReserve(idx_count, vtx_count);
    // Read the base index *after* reserving. With 16-bit indices ImGui may
    // open a new vertex-offset block inside PrimReserve and reset the current
    // index to 0; VtxBuffer.Size would then overflow ImDrawIdx and stitch the
    // triangles to the wrong vertices (visibly distorted circles).
    const unsigned int base = dl->_VtxCurrentIdx;

    dl->PrimWriteVtx(centre, uv,
                     ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, peak)));
    for (int r = 0; r <= rings; ++r)
    {
        const float t = (float)r / (float)rings;
        const float rr = radius * t;
        // Quadratic falloff keeps the core bright and the rim invisible.
        const float a = peak * (1.0f - t) * (1.0f - t);
        const ImU32 c = ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, a));
        for (int s = 0; s < segs; ++s)
        {
            const float ang = (float)s / (float)segs * 6.28318530718f;
            dl->PrimWriteVtx(ImVec2(centre.x + std::cos(ang) * rr,
                                    centre.y + std::sin(ang) * rr),
                             uv, c);
        }
    }

    // Centre fan.
    const unsigned int ring0 = base + 1;
    for (int s = 0; s < segs; ++s)
    {
        dl->PrimWriteIdx((ImDrawIdx)base);
        dl->PrimWriteIdx((ImDrawIdx)(ring0 + s));
        dl->PrimWriteIdx((ImDrawIdx)(ring0 + (s + 1) % segs));
    }
    // Ring-to-ring quads.
    for (int r = 0; r < rings; ++r)
    {
        const unsigned int a0 = base + 1 + r * segs;
        const unsigned int a1 = a0 + segs;
        for (int s = 0; s < segs; ++s)
        {
            const int n = (s + 1) % segs;
            dl->PrimWriteIdx((ImDrawIdx)(a0 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + n));
            dl->PrimWriteIdx((ImDrawIdx)(a0 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + n));
            dl->PrimWriteIdx((ImDrawIdx)(a0 + n));
        }
    }
}

ImVec4 mix4(const ImVec4 &a, const ImVec4 &b, float t)
{
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

ImU32 lerp_col(ImU32 a, ImU32 b, float t)
{
    t = clampf(t, 0.0f, 1.0f);
    const ImVec4 ca = ImGui::ColorConvertU32ToFloat4(a);
    const ImVec4 cb = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::GetColorU32(mix4(ca, cb, t));
}

// Shared liquid-glass surface used by the translation pill, floating dock,
// hover highlights and chrome buttons. Balances readability over bright and
// dark album artwork in both day and night themes.
void draw_glass_surface(ImDrawList *dl, ImVec2 p0, ImVec2 p1, float rounding,
                        float alpha, float accent_mix = 0.06f,
                        float shadow_alpha = 0.22f, float border_boost = 0.0f)
{
    if (alpha <= 0.002f || p1.x <= p0.x || p1.y <= p0.y)
        return;
    const bool light = ui_theme_is_light();
    const float max_r = std::min((p1.x - p0.x) * 0.5f, (p1.y - p0.y) * 0.5f);
    const float r = std::min(rounding, max_r);

    // Multi-layered soft drop shadow for realistic elevation.
    if (shadow_alpha > 0.001f)
    {
        dl->AddRectFilled(ImVec2(p0.x + imm_px(1.0f), p0.y + imm_px(3.0f)),
                          ImVec2(p1.x + imm_px(1.0f), p1.y + imm_px(5.0f)),
                          ui_with_alpha(IM_COL32(0, 0, 0, 255),
                                        shadow_alpha * 0.55f * alpha),
                          r);
        dl->AddRectFilled(ImVec2(p0.x + imm_px(2.0f), p0.y + imm_px(8.0f)),
                          ImVec2(p1.x + imm_px(2.0f), p1.y + imm_px(12.0f)),
                          ui_with_alpha(IM_COL32(0, 0, 0, 255),
                                        shadow_alpha * 0.45f * alpha),
                          r);
    }

    // Translucent base fill so text inside stays legible over bright covers.
    dl->AddRectFilled(
        p0, p1,
        ui_with_alpha(ui_col(ui_c().bg), (light ? 0.62f : 0.48f) * alpha), r);
    dl->AddRectFilled(
        p0, p1,
        ui_with_alpha(ui_overlay_u32(1.0f), (light ? 0.22f : 0.075f) * alpha),
        r);
    if (accent_mix > 0.001f)
        dl->AddRectFilled(p0, p1,
                          ui_with_alpha(ui_accent_u32(1.0f), accent_mix * alpha),
                          r);

    // Specular rim + subtle top-edge light catch.
    const ImU32 rim_col = lerp_col(ui_overlay_u32(1.0f), ui_accent_text_u32(),
                                   0.35f + 0.45f * border_boost);
    dl->AddRect(
        p0, p1,
        ui_with_alpha(rim_col, (0.18f + 0.24f * border_boost) * alpha), r,
        ImDrawFlags_None, imm_px(1.0f));
    const float inset = std::min((p1.x - p0.x) * 0.35f, r * 0.58f);
    if (p1.x - p0.x > inset * 2.0f + imm_px(8.0f))
    {
        dl->AddRectFilled(
            ImVec2(p0.x + inset, p0.y + imm_px(1.0f)),
            ImVec2(p1.x - inset, p0.y + imm_px(1.75f)),
            ui_with_alpha(IM_COL32(255, 255, 255, 255),
                          ((light ? 0.55f : 0.14f) + 0.12f * border_boost) *
                              alpha),
            imm_px(0.6f));
    }
}

// Chrome bars in the immersive stage use the app's own elevated surface
// token (the same near-opaque theme surface as menus/cards) instead of
// glass tinted by whatever artwork is behind them. Keeps day/night theme
// colours and the toolbar/dock reading like the rest of the application.
void draw_app_bar_surface(ImDrawList *dl, ImVec2 p0, ImVec2 p1, float rounding,
                          float alpha)
{
    if (alpha <= 0.002f || p1.x <= p0.x || p1.y <= p0.y)
        return;
    const float max_r = std::min((p1.x - p0.x) * 0.5f, (p1.y - p0.y) * 0.5f);
    const float r = std::min(rounding, max_r);
    const ImU32 shadow = ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.22f * alpha);
    dl->AddRectFilled(ImVec2(p0.x + imm_px(1.0f), p0.y + imm_px(3.0f)),
                      ImVec2(p1.x + imm_px(1.0f), p1.y + imm_px(5.0f)),
                      ui_with_alpha(shadow, 0.55f), r);
    dl->AddRectFilled(ImVec2(p0.x + imm_px(2.0f), p0.y + imm_px(8.0f)),
                      ImVec2(p1.x + imm_px(2.0f), p1.y + imm_px(12.0f)),
                      ui_with_alpha(shadow, 0.45f), r);
    // Sample the app's own ambient backdrop at the bar centre (album-cover /
    // accent wash over the theme bg), then lift it slightly toward the theme
    // surface. At 0.88 opacity it reads like the app's panels with a hint of
    // the immersive stage breathing through, rather than a flat dark slab.
    const ImVec2 centre((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    ImVec4 fill = mix4(ui_backdrop_sample(centre), ui_c().surface, 0.22f);
    fill.w = 1.0f;
    dl->AddRectFilled(p0, p1, ui_with_alpha(ui_col(fill), 0.88f * alpha), r);
    dl->AddRect(p0, p1, ui_with_alpha(ui_border_u32(), 0.90f * alpha), r, 0,
                imm_px(1.0f));
}

// Perfectly round acoustic wavefront: a vertex-interpolated ribbon with
//   - an asymmetric caustic profile (crisper leading crest, softer trailing
//     wake);
//   - a crest-to-rim colour shift from `rim_col` at the edges to `crest_col`
//     at the peak.
// No radial modulation: every row is a true circle around `centre`.
void soft_wave_ring(ImDrawList *dl, ImVec2 centre, float radius, float width,
                    ImVec4 rim_col, ImVec4 crest_col, float peak, int segs = 0)
{
    if (segs <= 0)
        segs = circle_segs(radius + width * 0.5f);
    if (radius <= 0.5f || width <= 0.25f || peak <= 0.0005f)
        return;
    constexpr int kRows = 8;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vtx_count = (kRows + 1) * segs;
    const int idx_count = kRows * segs * 6;
    dl->PrimReserve(idx_count, vtx_count);
    // Read the base index *after* reserving. With 16-bit indices ImGui may
    // open a new vertex-offset block inside PrimReserve and reset the current
    // index to 0; VtxBuffer.Size would then overflow ImDrawIdx and stitch the
    // triangles to the wrong vertices (visibly distorted circles).
    const unsigned int base = dl->_VtxCurrentIdx;

    const float inner = radius - width * 0.5f;
    constexpr float kCrest = 0.62f;
    for (int r = 0; r <= kRows; ++r)
    {
        const float t = (float)r / (float)kRows;
        // Asymmetric bell: softer trailing wake (t < kCrest), crisper leading
        // edge (t >= kCrest).
        const float norm =
            t < kCrest ? (t / kCrest) : ((1.0f - t) / (1.0f - kCrest));
        const float env = clampf(norm, 0.0f, 1.0f);
        const float bell = env * env;
        const float a = peak * bell;
        const ImVec4 col = mix4(rim_col, crest_col, bell);
        const ImU32 c = ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, a));
        const float base_rr = inner + width * t;
        for (int s = 0; s < segs; ++s)
        {
            const float ang = (float)s / (float)segs * 6.28318530718f;
            const float rr = std::max(0.5f, base_rr);
            dl->PrimWriteVtx(ImVec2(centre.x + std::cos(ang) * rr,
                                    centre.y + std::sin(ang) * rr),
                             uv, c);
        }
    }

    for (int r = 0; r < kRows; ++r)
    {
        const unsigned int a0 = base + r * segs;
        const unsigned int a1 = a0 + segs;
        for (int s = 0; s < segs; ++s)
        {
            const int n = (s + 1) % segs;
            dl->PrimWriteIdx((ImDrawIdx)(a0 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + n));
            dl->PrimWriteIdx((ImDrawIdx)(a0 + s));
            dl->PrimWriteIdx((ImDrawIdx)(a1 + n));
            dl->PrimWriteIdx((ImDrawIdx)(a0 + n));
        }
    }
}

// Luminous progress arc: constant width (so the ring stays evenly round),
// with colour and opacity ramping from the faint tail (`start_ang`) up to the
// bright leading head (`end_ang`).
void draw_luminous_arc(ImDrawList *dl, ImVec2 centre, float radius,
                       float start_ang, float end_ang, float thickness,
                       ImVec4 tail_col, ImVec4 head_col, float alpha,
                       int segs = 0)
{
    if (segs <= 0)
        segs = circle_segs(radius);
    if (radius <= 0.5f || thickness <= 0.25f || alpha <= 0.001f ||
        end_ang <= start_ang)
        return;
    const float span = end_ang - start_ang;
    const int steps = std::max(12, (int)std::ceil(segs * (span / 6.2831853f)));
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vtx_count = (steps + 1) * 2;
    const int idx_count = steps * 6;
    dl->PrimReserve(idx_count, vtx_count);
    // Read the base index *after* reserving. With 16-bit indices ImGui may
    // open a new vertex-offset block inside PrimReserve and reset the current
    // index to 0; VtxBuffer.Size would then overflow ImDrawIdx and stitch the
    // triangles to the wrong vertices (visibly distorted circles).
    const unsigned int base = dl->_VtxCurrentIdx;

    for (int i = 0; i <= steps; ++i)
    {
        const float u = (float)i / (float)steps;
        const float ang = start_ang + span * u;
        const float ca = std::cos(ang);
        const float sa = std::sin(ang);
        const float ease = 0.30f + 0.70f * (u * u * (3.0f - 2.0f * u));
        const float half_w = thickness * 0.5f;
        const ImVec4 col = mix4(tail_col, head_col, u);
        const ImU32 c =
            ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, alpha * ease));
        dl->PrimWriteVtx(ImVec2(centre.x + ca * (radius - half_w),
                                centre.y + sa * (radius - half_w)),
                         uv, c);
        dl->PrimWriteVtx(ImVec2(centre.x + ca * (radius + half_w),
                                centre.y + sa * (radius + half_w)),
                         uv, c);
    }

    for (int i = 0; i < steps; ++i)
    {
        const unsigned int a0 = base + (unsigned int)(i * 2);
        const unsigned int a1 = a0 + 2;
        dl->PrimWriteIdx((ImDrawIdx)(a0 + 0));
        dl->PrimWriteIdx((ImDrawIdx)(a0 + 1));
        dl->PrimWriteIdx((ImDrawIdx)(a1 + 1));
        dl->PrimWriteIdx((ImDrawIdx)(a0 + 0));
        dl->PrimWriteIdx((ImDrawIdx)(a1 + 1));
        dl->PrimWriteIdx((ImDrawIdx)(a1 + 0));
    }
}

// Four anchor points the ambient blooms wander between. Normalised so the
// layout survives window resizes.
const ImVec2 kBgCorners[4] = {
    ImVec2(0.17f, 0.24f), ImVec2(0.83f, 0.21f),
    ImVec2(0.80f, 0.79f), ImVec2(0.20f, 0.77f)};

unsigned bg_rand()
{
    static unsigned s = 0x2545F491u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

struct ImmersiveBg
{
    bool init = false;
    ImVec2 pos[3];
    ImVec2 target[3];
    int corner[3] = {0, 2, 1};
    double next_move[3] = {0.0, 0.0, 0.0};
};
ImmersiveBg g_bg;

ImmersiveAnim g_imm;
bool g_hint_done = false;
double g_hint_start = 0.0;

std::string fmt_time(int secs)
{
    if (secs < 0)
        secs = 0;
    const int m = secs / 60;
    const int s = secs % 60;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    return std::string(buf);
}

void draw_rows(ImDrawList *dl, ImFont *font, const TextLayout &lay, ImVec2 anchor,
               ImU32 col, float alpha, float scale, float glow,
               float karaoke = -1.0f, float unsung_tint = 0.0f,
               int align = 0, float soft_blur = 0.0f, int line_index = -1,
               int span_id = 0)
{
    if (alpha <= 0.001f)
        return;
    const float size = lay.size * scale;
    const float line_h = lay.line_h * scale;
    const float total_h = (float)lay.rows.size() * line_h;
    float y = anchor.y - total_h * 0.5f;
    const ImVec4 tint4 = ui_backdrop_tint();
    const ImU32 glow_col = lerp_col(ui_accent_text_u32(), ui_col(tint4), 0.28f);
    // Un-sung text stays readable but recedes; the accent "fills" it in as the
    // line plays, like a karaoke wipe.
    const ImU32 unsung_base =
        unsung_tint > 0.0f
            ? lerp_col(ui_text_dim_u32(), ui_accent_text_u32(),
                       0.42f * unsung_tint)
            : ui_text_dim_u32();
    const ImU32 unsung = ui_with_alpha(unsung_base, alpha * 0.80f);
    const bool karaoke_on = karaoke >= 0.0f && !lay.rows.empty();
    std::vector<float> row_w;
    float total_w = 0.0f;
    if (karaoke_on)
    {
        row_w.reserve(lay.rows.size());
        for (const TextRow &row : lay.rows)
        {
            const float w = measure(font, size, row.text);
            row_w.push_back(w);
            total_w += w;
        }
    }
    const float reveal_px = karaoke_on ? clampf(karaoke, 0.0f, 1.0f) * total_w : 0.0f;
    const float feather_px =
        std::clamp(size * kSweepFeatherScale, 26.0f, 44.0f);
    const float smooth_dt =
        (float)std::clamp((double)ImGui::GetIO().DeltaTime, 0.0, 0.10);
    const std::uint64_t track_gen =
        karaoke_on ? lyrics_track_generation() : 0;
    const std::uint64_t seek_epoch =
        karaoke_on ? lyrics_seek_epoch() : 0;
    float seen_w = 0.0f;

    for (std::size_t ri = 0; ri < lay.rows.size(); ++ri)
    {
        const TextRow &row = lay.rows[ri];
        const float w = karaoke_on ? row_w[ri] : measure(font, size, row.text);
        float x = anchor.x - w * 0.5f;
        if (align < 0)
            x = anchor.x;
        else if (align > 0)
            x = anchor.x - w;
        if (karaoke_on && !row.text.empty())
        {
            const float rem = reveal_px - seen_w;
            const float row_frac =
                w > 0.001f ? clampf(rem / w, 0.0f, 1.0f)
                           : (rem >= 0.0f ? 1.0f : 0.0f);
            if (row_frac >= 0.999f)
            {
                // Completed row: crisp full-alpha lit text, no gradient.
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(col, alpha), row.text.c_str());
            }
            else if (row_frac > 0.001f)
            {
                // Dimmed base first, then soft feathered active overlay.
                dl->AddText(font, size, ImVec2(x, y), unsung,
                            row.text.c_str());
                const float row_x0 = x;
                const float row_x1 = x + w;
                const float target_x = row_x0 + row_frac * w;
                const float sweep_x =
                    line_index >= 0
                        ? ui_lyrics_smooth_sweep(
                              track_gen, seek_epoch, line_index, (int)ri,
                              span_id, target_x, row_x0, row_x1, -1.0e9f,
                              smooth_dt)
                        : target_x;
                const int v0 = dl->VtxBuffer.Size;
                if (glow > 0.001f)
                {
                    const float o = 1.2f + 1.4f * glow;
                    const float ga = glow * 0.055f * alpha;
                    const ImU32 gc = ui_with_alpha(glow_col, ga);
                    dl->AddText(font, size, ImVec2(x - o, y), gc,
                                row.text.c_str());
                    dl->AddText(font, size, ImVec2(x + o, y), gc,
                                row.text.c_str());
                    dl->AddText(font, size, ImVec2(x, y - o), gc,
                                row.text.c_str());
                    dl->AddText(font, size, ImVec2(x, y + o), gc,
                                row.text.c_str());
                }
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(col, alpha), row.text.c_str());
                const int v1 = dl->VtxBuffer.Size;
                apply_horizontal_alpha_sweep(dl, v0, v1, sweep_x, feather_px,
                                             1.0f);
            }
            else
            {
                dl->AddText(font, size, ImVec2(x, y), unsung,
                            row.text.c_str());
            }
            seen_w += w;
        }
        else if (!row.text.empty())
        {
            if (glow > 0.01f)
            {
                const float o = (1.4f + 1.8f * glow) * scale;
                const float a = alpha * 0.075f * glow;
                dl->AddText(font, size, ImVec2(x - o, y),
                            ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x + o, y),
                            ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x, y - o),
                            ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x, y + o),
                            ui_with_alpha(glow_col, a), row.text.c_str());
            }
            // Subtle cinematic shallow depth-of-field feather on distant lines
            if (soft_blur > 0.05f && glow <= 0.01f)
            {
                const float bo = imm_px(1.1f) * soft_blur;
                const float ba = alpha * 0.24f * soft_blur;
                dl->AddText(font, size, ImVec2(x - bo, y),
                            ui_with_alpha(col, ba), row.text.c_str());
                dl->AddText(font, size, ImVec2(x + bo, y),
                            ui_with_alpha(col, ba), row.text.c_str());
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(col, alpha * (1.0f - 0.22f * soft_blur)),
                            row.text.c_str());
            }
            else
            {
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(col, alpha), row.text.c_str());
            }
        }
        y += line_h;
    }
}


// Active-line word renderer in the app's own style: supports multi-row wrap,
// exact left/center/right alignment, zero-rewrap optical scaling, vocal cadence
// lift, and sustained-note luminance breathing.
bool draw_words_app(ImDrawList *dl, ImFont *font, float base_size, ImVec2 anchor,
                    float max_w, const RichLyricLine &line, double t,
                    int line_index, const LyricsProgressView &progress,
                    double line_start_at, double line_end_at, float alpha,
                    float glow_tail = 0.0f, float base_line_h = 0.0f,
                    int align = 0, float scale = 1.0f, float vocal_energy = 0.0f,
                    ImU32 lit_override = 0, int span_id = 0)
{
    struct W
    {
        std::string text;
        std::string trimmed;
        double start;
        double end;
        std::vector<LyricSyllable> syllables;
    };
    std::vector<W> words;
    if (!line.words.empty())
        for (const LyricWord &w : line.words)
        {
            std::string tr = w.text;
            while (!tr.empty() && (tr.back() == ' ' || tr.back() == '\t'))
                tr.pop_back();
            words.push_back({w.text, std::move(tr), w.start_ms / 1000.0,
                             w.end_ms / 1000.0, w.syllables});
        }
    if (words.empty())
        return false; // line-only lyrics use the normal line renderer
    const double line_start = line_start_at >= 0.0 ? line_start_at
                                                   : line.start_ms / 1000.0;
    double line_end = line_end_at > line_start ? line_end_at
                                               : line.end_ms / 1000.0;
    if (line_end <= line_start)
        line_end = line_start + 4.0;
    if (words.size() > 1 && words.front().start <= 0.0)
    {
        double total = 0.0;
        for (const W &w : words)
            total += std::max(1, (int)w.text.size());
        double at = line_start;
        for (W &w : words)
        {
            const double share = (line_end - line_start) *
                                 (std::max(1, (int)w.text.size()) / total);
            w.start = at;
            w.end = at + share;
            at += share;
        }
    }
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        if (words[i].start <= 0.0)
            words[i].start = line_start;
        if (words[i].end <= words[i].start)
            words[i].end = i + 1 < words.size() ? words[i + 1].start
                                                : words[i].start + 0.4;
    }

    // Wrap decisions are computed at base_size so optical scaling never causes
    // words to jump rows mid-transition. Detect syllable-encoded providers
    // (Unison TTML: words ending with ' ' encode real word breaks while inner
    // syllables like "a","dre","na","line " omit trailing spaces) so we never
    // inject fake spaces inside a word!
    const float size = base_size * scale;
    const float base_space_w = measure(font, base_size, " ");
    const float draw_space_w = measure(font, size, " ");
    const bool has_spaces = line.text.find(' ') != std::string::npos;
    bool provider_encodes_spaces = false;
    for (const W &w : words)
    {
        if (!w.text.empty() && (w.text.back() == ' ' || w.text.back() == '\t'))
        {
            provider_encodes_spaces = true;
            break;
        }
    }

    std::vector<float> base_vis(words.size()), base_adv(words.size());
    std::vector<float> draw_vis(words.size()), draw_adv(words.size());
    std::vector<bool> word_break_after(words.size(), false);
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        const bool has_trail = !words[i].text.empty() &&
                               (words[i].text.back() == ' ' || words[i].text.back() == '\t');
        const bool needs_gap = !provider_encodes_spaces && !has_trail &&
                               i + 1 < words.size() && has_spaces;
        word_break_after[i] = has_trail || needs_gap;
        const float bw_full = measure(font, base_size, words[i].text);
        const float dw_full = measure(font, size, words[i].text);
        base_vis[i] = measure(font, base_size, words[i].trimmed);
        draw_vis[i] = measure(font, size, words[i].trimmed);
        base_adv[i] = bw_full + (needs_gap ? base_space_w : 0.0f);
        draw_adv[i] = dw_full + (needs_gap ? draw_space_w : 0.0f);
    }

    struct WordRow
    {
        std::size_t begin = 0;
        std::size_t end = 0;
        float width = 0.0f;
    };
    std::vector<WordRow> rows;
    {
        std::size_t r_start = 0;
        std::size_t last_break = 0;
        float r_w = 0.0f;
        for (std::size_t i = 0; i < words.size(); ++i)
        {
            if (i > r_start && r_w + base_vis[i] > max_w)
            {
                const std::size_t cut = (last_break > r_start) ? last_break : i;
                float exact_w = 0.0f;
                for (std::size_t k = r_start; k < cut; ++k)
                    exact_w += (k + 1 < cut) ? draw_adv[k] : draw_vis[k];
                rows.push_back({r_start, cut, exact_w});
                r_start = cut;
                last_break = cut;
                r_w = 0.0f;
                for (std::size_t k = r_start; k <= i; ++k)
                {
                    r_w += base_adv[k];
                    if (word_break_after[k])
                        last_break = k + 1;
                }
            }
            else
            {
                r_w += base_adv[i];
                if (word_break_after[i])
                    last_break = i + 1;
            }
        }
        if (r_start < words.size())
        {
            float exact_w = 0.0f;
            for (std::size_t k = r_start; k < words.size(); ++k)
                exact_w += (k + 1 < words.size()) ? draw_adv[k] : draw_vis[k];
            rows.push_back({r_start, words.size(), exact_w});
        }
    }
    if (rows.empty())
        return false;

    const float row_h = (base_line_h > 0.0f ? base_line_h : base_size * 1.26f) * scale;
    const float total_h = (float)rows.size() * row_h;
    float row_y = anchor.y - total_h * 0.5f;
    const ImU32 base_accent = lit_override ? lit_override : ui_accent_text_u32();
    const ImU32 accent =
        ui_theme_is_light()
            ? base_accent
            : lerp_col(base_accent, IM_COL32(255, 255, 255, 255), 0.24f);
    const ImVec4 tint4 = ui_backdrop_tint();
    const ImU32 bloom_col = lerp_col(base_accent, ui_col(tint4), 0.32f);
    const ImU32 dim =
        ui_theme_is_light()
            ? ui_text_dim_u32()
            : lerp_col(ui_text_dim_u32(), IM_COL32(255, 255, 255, 255), 0.14f);
    const float lift_max = imm_px(kActiveWordLiftPx);
    const float feather_px =
        std::clamp(size * kSweepFeatherScale, 26.0f, 44.0f);
    const float smooth_dt =
        (float)std::clamp((double)ImGui::GetIO().DeltaTime, 0.0, 0.10);
    const std::uint64_t track_gen = lyrics_track_generation();
    const std::uint64_t seek_epoch = lyrics_seek_epoch();
    bool line_past = false, line_active = false, line_future = false;
    if (progress.line < 0 || line_index > progress.line)
        line_future = true;
    else if (line_index < progress.line)
        line_past = true;
    else
        line_active = true;
    (void)line_future;

    // Ratcheted fill width for one word. Each syllable's own laid-out width is
    // measured at the exact rendered font size instead of interpolating over
    // a fluctuating multi-line/total width.
    auto word_fill_px = [&](std::size_t wi) -> float {
        if (draw_vis[wi] <= 0.0f)
            return 0.0f;
        if (line_past)
            return draw_vis[wi];
        if (!line_active || progress.word < 0 || (int)wi > progress.word)
            return 0.0f;
        if ((int)wi < progress.word)
            return draw_vis[wi];
        const float fill01 =
            std::isfinite(progress.fill)
                ? std::clamp(progress.fill, 0.0f, 1.0f)
                : 0.0f;
        const W &w = words[wi];
        if (w.syllables.empty())
            return std::clamp(draw_vis[wi] * fill01, 0.0f, draw_vis[wi]);
        if (progress.syllable < 0)
            return 0.0f;
        float cursor = 0.0f;
        for (std::size_t si = 0; si < w.syllables.size(); ++si)
        {
            const LyricSyllable &s = w.syllables[si];
            const float sw = measure(font, size, s.text);
            if (sw <= 0.01f)
                continue;
            if ((int)si < progress.syllable)
            {
                cursor += sw;
                continue;
            }
            if ((int)si == progress.syllable)
                return std::clamp(cursor + sw * fill01, 0.0f, draw_vis[wi]);
            break;
        }
        return std::clamp(cursor, 0.0f, draw_vis[wi]);
    };

    for (std::size_t ri = 0; ri < rows.size(); ++ri)
    {
        const WordRow &row = rows[ri];
        float x = anchor.x - row.width * 0.5f;
        if (align < 0)
            x = anchor.x;
        else if (align > 0)
            x = anchor.x - row.width;
        const float row_x0 = x;
        const float row_x1 = x + row.width;

        int gap_next_wi = -1;
        float gap_lead_sweep_x = 0.0f;
        for (std::size_t wi = row.begin; wi < row.end; ++wi)
        {
            const W &w = words[wi];
            const bool past = line_past ||
                              (line_active && progress.word >= 0 &&
                               (int)wi < progress.word);
            const bool active_word =
                line_active && progress.word >= 0 &&
                (int)wi == progress.word;
            const float fill_w =
                (past || active_word) ? word_fill_px(wi) : 0.0f;
            const bool complete =
                past ||
                (active_word && fill_w >= draw_vis[wi] - 0.01f);
            const double span = std::max(0.05, w.end - w.start);
            const float fill_ratio =
                draw_vis[wi] > 0.01f
                    ? std::clamp(fill_w / draw_vis[wi], 0.0f, 1.0f)
                    : (complete ? 1.0f : 0.0f);
            float lift = 0.0f;
            if (complete)
            {
                const float settle =
                    lyrics_clock::span_fill(w.end, w.end + 0.26, t);
                lift = -lift_max * (1.0f - ease_out(settle));
            }
            else if (active_word)
            {
                lift = -lift_max *
                       ease_out(clampf(fill_ratio * 1.6f, 0.0f, 1.0f));
            }
            const float y = row_y + lift;

            float sweep_x = 0.0f;
            bool gap_lead = false;
            bool active_at_word_tail = false;
            if (active_word)
            {
                float fill01 =
                    std::isfinite(progress.fill)
                        ? std::clamp(progress.fill, 0.0f, 1.0f)
                        : 0.0f;
                bool valid_seg = true;
                if (!w.syllables.empty() && progress.syllable < 0)
                    valid_seg = false;
                if (!valid_seg)
                    fill01 = 0.0f;
                float seg_x0 = x;
                float seg_x1 = x + draw_vis[wi];
                double seg_start = w.start;
                double seg_end = w.end;
                const int last_syllable = (int)w.syllables.size() - 1;
                const bool at_word_tail =
                    w.syllables.empty() || progress.syllable == last_syllable;
                active_at_word_tail = at_word_tail;
                if (!w.syllables.empty() && progress.syllable >= 0)
                {
                    float cursor = 0.0f;
                    int si = 0;
                    for (const LyricSyllable &s : w.syllables)
                    {
                        const float sw = measure(font, size, s.text);
                        if (sw <= 0.01f)
                            continue;
                        if (si == progress.syllable)
                        {
                            seg_x0 = x + cursor;
                            seg_x1 = seg_x0 + sw;
                            seg_start = s.start_ms / 1000.0;
                            seg_end = s.end_ms / 1000.0;
                            break;
                        }
                        cursor += sw;
                        ++si;
                    }
                }
                const float target_base =
                    seg_x0 + fill01 * (seg_x1 - seg_x0);
                float target_x = target_base;
                float max_x = seg_x1;
                const float min_x = row_x0;
                const double seg_dur =
                    std::max(0.001, seg_end - seg_start);
                const float lag_fill = clampf(
                    (float)((t - 0.05 - seg_start) / seg_dur), 0.0f, 1.0f);
                float lag_floor_x =
                    seg_x0 + lag_fill * (seg_x1 - seg_x0);
                if (at_word_tail && fill01 >= 0.999f)
                {
                    target_x = seg_x1;
                    max_x = seg_x1;
                    if (wi + 1 < row.end)
                    {
                        const double gap = words[wi + 1].start - w.end;
                        if (gap > 0.0 && gap <= 0.180 && t >= w.end &&
                            t < words[wi + 1].start)
                        {
                            const float word_end_x = x + draw_vis[wi];
                            const float next_x = x + draw_adv[wi];
                            const float ratio = clampf(
                                (float)((t - w.end) / gap), 0.0f, 1.0f);
                            target_x = word_end_x +
                                       ratio * (next_x - word_end_x);
                            max_x = next_x;
                            const float lag_ratio = clampf(
                                (float)((t - 0.05 - w.end) / gap), 0.0f,
                                1.0f);
                            lag_floor_x = word_end_x +
                                          lag_ratio *
                                              (next_x - word_end_x);
                            gap_lead = true;
                        }
                    }
                }
                if (max_x > row_x1)
                    max_x = row_x1;
                if (max_x < min_x)
                    max_x = min_x;
                sweep_x = ui_lyrics_smooth_sweep(
                    track_gen, seek_epoch, line_index, (int)ri, span_id,
                    target_x, min_x, max_x, lag_floor_x, smooth_dt);
                if (gap_lead)
                {
                    gap_next_wi = (int)wi + 1;
                    gap_lead_sweep_x = sweep_x;
                }
            }

            if (complete)
            {
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(accent, alpha), w.text.c_str());
                if (wi + 1 == words.size() && glow_tail > 0.001f &&
                    !w.trimmed.empty())
                {
                    const char *begin = w.trimmed.c_str();
                    const char *endp = begin + w.trimmed.size();
                    const char *last = begin;
                    const char *it = begin;
                    while (it < endp)
                    {
                        last = it;
                        it = next_cp(it, endp);
                    }
                    const std::string glyph(last,
                                            (std::size_t)(endp - last));
                    const float prefix = measure(
                        font, size,
                        std::string(begin, (std::size_t)(last - begin)));
                    const float boost =
                        clampf((float)((t - w.end) / 0.12), 0.0f, 1.0f) *
                        glow_tail;
                    const float gs = size * (1.0f + 0.055f * boost);
                    const float gw0 = measure(font, size, glyph);
                    const float gw = measure(font, gs, glyph);
                    const float dx = (gw0 - gw) * 0.5f;
                    const float dy = (size - gs) * 0.5f;
                    const float o = 1.5f;
                    const float a = alpha * 0.10f * glow_tail;
                    dl->AddText(font, gs, ImVec2(x + prefix + dx - o, y + dy),
                                ui_with_alpha(bloom_col, a), glyph.c_str());
                    dl->AddText(font, gs, ImVec2(x + prefix + dx + o, y + dy),
                                ui_with_alpha(bloom_col, a), glyph.c_str());
                    dl->AddText(font, gs,
                                ImVec2(x + prefix + dx, y + dy - o),
                                ui_with_alpha(bloom_col, a), glyph.c_str());
                    dl->AddText(font, gs,
                                ImVec2(x + prefix + dx, y + dy + o),
                                ui_with_alpha(bloom_col, a), glyph.c_str());
                    if (boost > 0.001f)
                        dl->AddText(font, gs,
                                    ImVec2(x + prefix + dx, y + dy),
                                    ui_with_alpha(accent, alpha * boost),
                                    glyph.c_str());
                }
            }
            else if (!active_word)
            {
                dl->AddText(font, size, ImVec2(x, y),
                            ui_with_alpha(dim, alpha), w.text.c_str());
                if ((int)wi == gap_next_wi && gap_lead_sweep_x > 0.0f)
                {
                    const int v0 = dl->VtxBuffer.Size;
                    dl->AddText(font, size, ImVec2(x, y),
                                ui_with_alpha(accent, alpha),
                                w.text.c_str());
                    const int v1 = dl->VtxBuffer.Size;
                    apply_horizontal_alpha_sweep(
                        dl, v0, v1, gap_lead_sweep_x, feather_px, 1.0f);
                }
            }
            else
            {
                const float p = fill_ratio;
                float fill01 =
                    std::isfinite(progress.fill)
                        ? std::clamp(progress.fill, 0.0f, 1.0f)
                        : 0.0f;
                if (!w.syllables.empty() && progress.syllable < 0)
                    fill01 = 0.0f;
                if (w.trimmed.empty())
                {
                    dl->AddText(font, size, ImVec2(x, y),
                                ui_with_alpha(dim, alpha), w.text.c_str());
                }
                else
                {
                    // Long-held vocal note (>= 0.85 s): subtle breathing bloom
                    // that swells gently with the audio energy while held.
                    const bool sustained = span >= 0.85;
                    const float sustain_env =
                        sustained
                            ? std::sin(p * 3.1415926f) *
                                  (0.45f + 0.55f * vocal_energy)
                            : 0.0f;
                    if (sustain_env > 0.05f)
                    {
                        const ImVec2 wc(x + draw_vis[wi] * 0.5f,
                                        y + size * 0.52f);
                        soft_glow(
                            dl, wc,
                            std::max(size * 0.9f, draw_vis[wi] * 0.65f),
                            ImGui::ColorConvertU32ToFloat4(bloom_col),
                            0.11f * sustain_env * alpha, 3, 28);
                    }
                    dl->AddText(font, size, ImVec2(x, y),
                                ui_with_alpha(dim, alpha),
                                w.trimmed.c_str());
                    if (fill01 > 0.001f && fill_w > 0.01f)
                    {
                        if (active_at_word_tail && fill01 >= 0.999f)
                        {
                            dl->AddText(font, size, ImVec2(x, y),
                                        ui_with_alpha(accent, alpha),
                                        w.trimmed.c_str());
                        }
                        else
                        {
                            const int v0 = dl->VtxBuffer.Size;
                            dl->AddText(font, size, ImVec2(x, y),
                                        ui_with_alpha(accent, alpha),
                                        w.trimmed.c_str());
                            if (sustain_env > 0.05f)
                            {
                                const ImVec2 wc(x + draw_vis[wi] * 0.5f,
                                                y + size * 0.52f);
                                soft_glow(
                                    dl, wc,
                                    std::max(size * 0.9f,
                                             draw_vis[wi] * 0.65f),
                                    ImGui::ColorConvertU32ToFloat4(bloom_col),
                                    0.09f * sustain_env * alpha, 3, 28);
                            }
                            const int v1 = dl->VtxBuffer.Size;
                            apply_horizontal_alpha_sweep(
                                dl, v0, v1, sweep_x, feather_px, 1.0f);
                        }
                    }
                }
            }

            x += draw_adv[wi];
        }
        row_y += row_h;
    }
    return true;
}

// Shared cover-sleeve renderer used by both the centred no-lyrics card and the
// split-view left artwork column: ambient palette aura, multi-pass elevation
// shadow, sharp rounded cover, specular glass rim, hover feedback and metadata.
float draw_cover_artwork(ImDrawList *dl, const Track &display, ImVec2 centre,
                         float art, float max_text_w, float title_size,
                         float alpha, float y_shift, float bass, float beat,
                         bool hover_hint, float hover_t)
{
    const ImVec2 cc(centre.x, centre.y + y_shift);
    const ImVec2 p0(cc.x - art * 0.5f, cc.y - art * 0.56f);
    const ImVec2 p1(p0.x + art, p0.y + art);
    const float rounding = std::max(10.0f, art * 0.040f);

    // Ambient album-tinted aura behind the sharp artwork so the sleeve glows
    // gently into the stage and breathes with bass/beat transients.
    TextureColor palette[3];
    ImVec4 aura_col = mix4(ui_backdrop_tint(),
                           ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f)),
                           0.28f);
    if (texture_cover_palette(display.thumbnail_url, palette) && palette[1].valid)
        aura_col = mix4(ImVec4(palette[1].r, palette[1].g, palette[1].b, 1.0f),
                        ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f)),
                        0.22f);
    const float day = clampf(ui_theme_progress(), 0.0f, 1.0f);
    const ImVec2 art_mid((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    soft_glow(dl, art_mid, art * (0.95f + 0.08f * bass + 0.12f * beat),
              aura_col,
              (0.16f + 0.08f * bass + 0.08f * beat + 0.06f * hover_t) *
                  (1.0f - 0.35f * day) * alpha,
              6, 72);

    // Multi-pass soft shadow for natural card depth.
    dl->AddRectFilled(
        ImVec2(p0.x + imm_px(4.0f), p0.y + imm_px(10.0f)),
        ImVec2(p1.x + imm_px(4.0f), p1.y + imm_px(10.0f)),
        ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.24f * alpha), rounding);
    dl->AddRectFilled(
        ImVec2(p0.x + imm_px(10.0f), p0.y + imm_px(20.0f)),
        ImVec2(p1.x + imm_px(10.0f), p1.y + imm_px(24.0f)),
        ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.22f * alpha), rounding);

    TextureInfo ti = texture_cover_info(display.thumbnail_url, display.id);
    if (ti.id != 0)
    {
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (cover_uv(ti, art, art, u0, v0, u1, v1))
            dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, p0, p1,
                                ImVec2(u0, v0), ImVec2(u1, v1),
                                ui_with_alpha(IM_COL32_WHITE, alpha), rounding);
    }
    else
    {
        dl->AddRectFilled(p0, p1, ui_with_alpha(ui_accent_u32(0.22f), alpha),
                          rounding);
        dl->AddRect(p0, p1, ui_with_alpha(ui_accent_u32(0.35f), alpha),
                    rounding, 0, 1.0f);
    }

    // Crisp glass sleeve rim + top specular edge catch.
    const ImU32 rim =
        lerp_col(ui_overlay_u32(1.0f), ui_accent_text_u32(),
                 0.25f + 0.55f * hover_t);
    dl->AddRect(p0, p1,
                ui_with_alpha(rim, (0.16f + 0.34f * hover_t) * alpha),
                rounding, ImDrawFlags_None, imm_px(1.0f + 0.5f * hover_t));
    dl->AddRectFilled(
        ImVec2(p0.x + rounding * 0.6f, p0.y + imm_px(1.0f)),
        ImVec2(p1.x - rounding * 0.6f, p0.y + imm_px(1.8f)),
        ui_with_alpha(IM_COL32(255, 255, 255, 255),
                      ((ui_theme_is_light() ? 0.42f : 0.14f) +
                       0.12f * hover_t) *
                          alpha),
        imm_px(0.6f));

    // Subtle frosted badge on cover hover so click-to-exit is discoverable.
    if (hover_hint && hover_t > 0.02f)
    {
        const char *hint = "Exit fullscreen";
        const float hs = imm_px(12.5f);
        const float hw = measure(g_ui_fonts.medium, hs, hint);
        const float pw = hw + imm_px(24.0f);
        const float ph = hs + imm_px(12.0f);
        const ImVec2 hp0(cc.x - pw * 0.5f, p1.y - ph - imm_px(14.0f));
        const ImVec2 hp1(hp0.x + pw, hp0.y + ph);
        draw_glass_surface(dl, hp0, hp1, ph * 0.5f, alpha * hover_t, 0.08f,
                           0.28f, 0.5f);
        dl->AddText(g_ui_fonts.medium, hs,
                    ImVec2(cc.x - hw * 0.5f, hp0.y + (ph - hs) * 0.5f - imm_px(1.0f)),
                    ui_with_alpha(ui_text_u32(), 0.94f * alpha * hover_t), hint);
    }

    float ty = p1.y + std::max(20.0f, art * 0.065f);
    const std::string title = ui_ellipsize(
        g_ui_fonts.semibold, title_size,
        display.title.empty() ? "Nothing playing" : display.title, max_text_w);
    const float tw = measure(g_ui_fonts.semibold, title_size, title);
    dl->AddText(g_ui_fonts.semibold, title_size,
                ImVec2(cc.x - tw * 0.5f, ty),
                ui_with_alpha(ui_text_u32(), 0.96f * alpha), title.c_str());
    ty += title_size * 1.34f;
    if (!display.artist.empty())
    {
        const float as = std::max(14.0f, title_size * 0.54f);
        const std::string ar =
            ui_ellipsize(g_ui_fonts.medium, as, display.artist, max_text_w * 0.94f);
        const float aw = measure(g_ui_fonts.medium, as, ar);
        dl->AddText(g_ui_fonts.medium, as, ImVec2(cc.x - aw * 0.5f, ty),
                    ui_with_alpha(ui_text_dim_u32(), 0.88f * alpha), ar.c_str());
        ty += as * 1.36f;
    }
    if (!display.album.empty() && display.album != display.title)
    {
        const float als = std::max(12.5f, title_size * 0.43f);
        const std::string al =
            ui_ellipsize(g_ui_fonts.body, als, display.album, max_text_w * 0.90f);
        const float alw = measure(g_ui_fonts.body, als, al);
        dl->AddText(g_ui_fonts.body, als, ImVec2(cc.x - alw * 0.5f, ty),
                    ui_with_alpha(ui_text_muted_u32(), 0.78f * alpha), al.c_str());
        ty += als * 1.45f;
    }

    // Minimalist symmetric 18-bar hairline spectrum beneath the track metadata.
    // Anti-slop discipline: only visible while live audio energy is active,
    // fading completely away when silent or paused so negative space stays pure.
    if (alpha > 0.05f && art >= imm_px(180.0f))
    {
        float max_spec = 0.0f;
        for (int b = 0; b < 18; ++b)
            max_spec = std::max(max_spec, g_imm.spec_bars[b]);
        const float spec_vis = clampf(max_spec * 5.0f, 0.0f, 1.0f);
        if (spec_vis > 0.01f)
        {
            constexpr int kBars = 18;
            const float spec_w = std::min(art * 0.54f, max_text_w * 0.58f);
            const float bar_w = imm_px(2.4f);
            const float step = spec_w / (float)(kBars - 1);
            const float max_h = imm_px(16.0f);
            const float base_y = ty + imm_px(14.0f);
            const float x0 = cc.x - spec_w * 0.5f;
            const ImU32 bar_lo = ui_with_alpha(ui_text_muted_u32(), 0.28f * alpha * spec_vis);
            const ImU32 bar_hi = ui_with_alpha(ui_accent_text_u32(), 0.82f * alpha * spec_vis);
            for (int b = 0; b < kBars; ++b)
            {
                const float h_norm = clampf(g_imm.spec_bars[b], 0.0f, 1.0f);
                const float bh = imm_px(2.2f) + max_h * h_norm;
                const float bx = x0 + (float)b * step;
                const ImU32 bc = lerp_col(bar_lo, bar_hi, clampf(h_norm * 1.35f, 0.0f, 1.0f));
                dl->AddRectFilled(ImVec2(bx - bar_w * 0.5f, base_y - bh * 0.5f),
                                  ImVec2(bx + bar_w * 0.5f, base_y + bh * 0.5f),
                                  bc, bar_w * 0.5f);
            }
        }
    }
    // Bottom of the metadata + spectrum stack, in screen space, so status
    // lines below the cover card can be laid out without colliding with it.
    return ty + (art >= imm_px(180.0f) ? imm_px(26.0f) : imm_px(4.0f));
}

// Artwork-only state: while lyrics are loading (or when a track has none),
// show the cover, title and artist instead of an empty message. The blurred
// cover already lives in the backdrop; this is the sharp card on top.
float draw_cover_card(ImDrawList *dl, const Track &display, ImVec2 focal,
                      float w, float h, float alpha, float y_shift = 0.0f,
                      float bass = 0.0f, float beat = 0.0f,
                      bool hover_hint = false, float hover_t = 0.0f)
{
    if (alpha <= 0.003f)
        return 0.0f;
    const float s = std::min(w, h);
    const float art = std::min(s * 0.48f, std::min(w * 0.44f, 520.0f));
    const float title_size = std::max(22.0f, std::min(38.0f, art * 0.09f));
    return draw_cover_artwork(dl, display, ImVec2(focal.x, focal.y - art * 0.06f), art,
                              w * 0.78f, title_size, alpha, y_shift, bass, beat,
                              hover_hint, hover_t);
}

// The artwork column kept from the immersive experiment: wide windows put the
// sharp cover on the left and the existing line-timed lyrics on the right.
float draw_cover_column(ImDrawList *dl, const Track &display, ImVec2 centre,
                        float col_w, float h, float alpha, float y_shift = 0.0f,
                        float bass = 0.0f, float beat = 0.0f,
                        bool hover_hint = false, float hover_t = 0.0f)
{
    if (alpha <= 0.003f)
        return 0.0f;
    const float art = std::min(std::min(col_w * 0.86f, h * 0.50f), imm_px(480.0f));
    const float title_size = std::max(21.0f, std::min(34.0f, art * 0.084f));
    return draw_cover_artwork(dl, display, centre, art, col_w * 0.96f, title_size,
                              alpha, y_shift, bass, beat, hover_hint, hover_t);
}

bool draw_transport_button(AppState &state, const char *id, UiIcon icon, ImVec2 centre,
                           float size, bool primary, float alpha, const char *tip)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorScreenPos(ImVec2(centre.x - size * 0.5f, centre.y - size * 0.5f));
    ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();
    const bool pressed = ImGui::IsItemActive();
    const bool clicked = ImGui::IsItemClicked();

    const float s = size * (primary ? 0.40f : 0.36f) *
                    (hovered ? 1.06f : 1.0f) * (pressed ? 0.97f : 1.0f);
    if (primary)
        dl->AddCircleFilled(centre, size * 0.5f, ui_with_alpha(ui_accent_u32(), alpha), 40);
    else if (hovered)
        dl->AddCircleFilled(centre, size * 0.5f, ui_with_alpha(ui_overlay_u32(0.10f), alpha), 32);

    const ImU32 col = primary ? ui_with_alpha(ui_col(ui_c().on_accent), alpha)
                              : ui_with_alpha(hovered ? ui_text_u32() : ui_text_dim_u32(), alpha);
    ui_draw_icon(dl, icon, centre, s, col, primary ? 1.6f : 1.5f);
    if (hovered)
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (tip)
            ImGui::SetTooltip("%s", tip);
    }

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
    return clicked;
}

int next_nonempty_index(const Lyrics &lx, int from)
{
    for (int i = std::max(0, from); i < (int)lx.lines.size(); ++i)
        if (!is_blank_lyric(lx.lines[i]))
            return i;
    return -1;
}

// Instrumental rows count as blank for the loading bar: empty strings and
// notation such as ♪ / ♫ / "...". Real words never do.
bool is_blank_lyric(const std::string &s)
{
    std::string trimmed;
    for (unsigned char c : s)
        if (c > ' ')
            trimmed += (char)std::tolower(c);
    if (trimmed == "[music]" || trimmed == "[muzica]" || trimmed == "[muzică]" ||
        trimmed == "[instrumental]" || trimmed == "(instrumental)" ||
        trimmed == "(music)" || trimmed == "[interlude]" || trimmed == "[solo]")
        return true;
    const std::string marks[] = {"♪", "♫", "♩", "♬", "🎵", "🎶", "🎼", "…",
                                 "...", "--", "-", "*", "•", "·"};
    std::size_t i = 0;
    while (i < s.size())
    {
        const unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            ++i;
            continue;
        }
        bool matched = false;
        for (const std::string &mark : marks)
        {
            if (!mark.empty() && s.compare(i, mark.size(), mark) == 0)
            {
                i += mark.size();
                matched = true;
                break;
            }
        }
        if (!matched)
            return false;
    }
    return true;
}

int next_real_index(const Lyrics &lx, int from)
{
    for (int i = std::max(0, from); i < (int)lx.lines.size(); ++i)
        if (!is_blank_lyric(lx.lines[(std::size_t)i]))
            return i;
    return -1;
}

double lyric_start_time(const Lyrics &lx, int i)
{
    if (i < 0 || i >= (int)lx.lines.size())
        return -1.0;
    if (i < (int)lx.rich.size() && lx.rich[(std::size_t)i].start_ms > 0)
        return lx.rich[(std::size_t)i].start_ms / 1000.0;
    if (i < (int)lx.times.size() && lx.times[(std::size_t)i] >= 0)
        return lx.times[(std::size_t)i];
    return -1.0;
}

// Binary-search the sanitized monotonic line starts: last line with start <= t.
int lyric_line_at_time(const Lyrics &lx, double t)
{
    if (lx.lines.empty() || !std::isfinite(t))
        return -1;
    std::vector<int> starts;
    starts.reserve(lx.lines.size());
    int prev = 0;
    for (int i = 0; i < (int)lx.lines.size(); ++i)
    {
        double st = lyric_start_time(lx, i);
        int ms = 0;
        if (st >= 0.0 && std::isfinite(st))
        {
            const double v = st * 1000.0;
            ms = (int)std::lround(std::clamp(v, 0.0,
                                              (double)std::numeric_limits<int>::max() - 1.0));
        }
        if (ms < prev)
            ms = prev;
        prev = ms;
        starts.push_back(ms);
    }
    const double tv = t * 1000.0;
    const int t_ms = (int)std::lround(std::clamp(
        tv, (double)std::numeric_limits<int>::min() + 1.0,
        (double)std::numeric_limits<int>::max() - 1.0));
    return lyrics_clock::active_line_binary_search(starts, t_ms);
}

double lyric_end_time(const Lyrics &lx, int i)
{
    if (i < 0 || i >= (int)lx.lines.size())
        return -1.0;
    if (i < (int)lx.rich.size() &&
        lx.rich[(std::size_t)i].end_ms > lx.rich[(std::size_t)i].start_ms)
        return lx.rich[(std::size_t)i].end_ms / 1000.0;
    return -1.0;
}

bool has_word_timings(const Lyrics &lx, int i)
{
    return i >= 0 && i < (int)lx.rich.size() &&
           !lx.rich[(std::size_t)i].words.empty();
}

// Most cached lyrics only carry line timestamps. In that case the original
// start is often placed a little before the vocal, so synthesising word times
// from it makes letters brighten early. Hold those lines back by a fraction of
// their own gap; lines with real word timings keep the provider's timing.
double lyric_vocal_guard(const Lyrics &lx, int i)
{
    if (has_word_timings(lx, i))
        return 0.0;
    const double start = lyric_start_time(lx, i);
    if (start < 0.0)
        return 0.0;
    double end = lyric_end_time(lx, i);
    if (end <= start && i + 1 < (int)lx.lines.size())
        end = lyric_start_time(lx, i + 1);
    if (end <= start)
        end = start + 2.5;
    return clampf((float)((end - start) * 0.12), 0.10f, 0.40f);
}

double effective_start_time(const Lyrics &lx, int i)
{
    const double start = lyric_start_time(lx, i);
    return start < 0.0 ? start : start + lyric_vocal_guard(lx, i);
}

// Two singers are not reliably encoded with the same timestamp. Providers may
// give them overlapping intervals (A 10-14, B 12-16) or identical ones. Group
// by real interval overlap instead of start-time proximity, otherwise the
// second singer is treated as the next distinct line and the first stops
// sweeping too early.
const double kOverlapMinSec = 0.18;
const double kOverlapMinRatio = 0.12;
const double kStartEpsilon = 0.05;

double inferred_line_end(const Lyrics &lx, int i)
{
    const double start = lyric_start_time(lx, i);
    if (start < 0.0)
        return -1.0;

    double end = lyric_end_time(lx, i);
    if (end <= start && i < (int)lx.rich.size() &&
        !lx.rich[(std::size_t)i].words.empty())
    {
        const auto &words = lx.rich[(std::size_t)i].words;
        end = words.back().end_ms / 1000.0;
    }
    if (end <= start)
    {
        // Duplicate rows share a start; skip them and use the next genuinely
        // new line as this row's end.
        for (int j = i + 1; j < (int)lx.lines.size(); ++j)
        {
            const double sj = lyric_start_time(lx, j);
            if (sj > start + kStartEpsilon)
            {
                end = sj;
                break;
            }
        }
    }
    if (end <= start)
        end = start + 2.5;
    return end;
}

// Connected components of overlapping lyric intervals. Rows in one component
// are sung together and stay lit until the next component starts.
std::vector<std::vector<int>> lyric_overlap_components(const Lyrics &lx)
{
    std::vector<std::vector<int>> components;
    std::vector<int> current;
    double component_start = 0.0;
    double component_end = 0.0;

    for (int i = 0; i < (int)lx.lines.size(); ++i)
    {
        const double start = lyric_start_time(lx, i);
        const double end = inferred_line_end(lx, i);
        if (start < 0.0 || end <= start)
            continue;

        if (current.empty())
        {
            current.push_back(i);
            component_start = start;
            component_end = end;
            continue;
        }

        const double overlap = std::min(component_end, end) - start;
        const double shorter = std::min(component_end - component_start,
                                        end - start);
        const bool same_voice = overlap >= kOverlapMinSec &&
                                overlap >= kOverlapMinRatio * shorter;
        if (same_voice)
        {
            current.push_back(i);
            component_end = std::max(component_end, end);
        }
        else
        {
            components.push_back(current);
            current.clear();
            current.push_back(i);
            component_start = start;
            component_end = end;
        }
    }
    if (!current.empty())
        components.push_back(current);
    return components;
}

std::vector<int> lyric_component_for_index(const Lyrics &lx, int index)
{
    for (const auto &component : lyric_overlap_components(lx))
        for (int i : component)
            if (i == index)
                return component;
    return std::vector<int>{index};
}

double effective_end_time(const Lyrics &lx, int i)
{
    const double start = lyric_start_time(lx, i);
    if (start < 0.0)
        return -1.0;

    // Keep the sweep alive through every row in the same singer group. The
    // next distinct component, not the next timestamp, ends this line.
    const std::vector<int> group = lyric_component_for_index(lx, i);
    double next = -1.0;
    for (int j = i + 1; j < (int)lx.lines.size(); ++j)
    {
        if (std::find(group.begin(), group.end(), j) != group.end())
            continue;
        const double sj = lyric_start_time(lx, j);
        if (sj > start)
        {
            next = sj;
            break;
        }
    }

    double end = inferred_line_end(lx, i);
    if (next > 0.0 && (end <= start || next > end))
        end = next;
    return end + lyric_vocal_guard(lx, i);
}

float line_karaoke_fraction(const Lyrics &lx, int i, double t)
{
    const double t0 = effective_start_time(lx, i);
    if (t0 < 0.0)
        return -1.0f;
    double t1 = effective_end_time(lx, i);
    if (!(t1 > t0))
        t1 = t0 + 0.5;
    return lyrics_clock::span_fill(t0, t1, t);
}

std::vector<int> immersive_active_group(const Lyrics &lx,
                                        const LyricsProgressView &progress)
{
    std::vector<int> group;
    if (!lx.synced || lx.lines.empty())
        return group;
    if (progress.line < 0 || progress.line >= (int)lx.lines.size())
        return group;
    // The latched line is monotonic within a seek epoch, so the active group
    // can never slide back to an earlier verse on jitter/stale polls.
    return lyric_component_for_index(lx, progress.line);
}

// Horizontal loading bar for the opening intro and long instrumental runs.
// Timestamps own the fill; live bass/guitar/treble levels only give the wave
// layers motion and weight. Each loader is consumed by lyric index so it never
// replays inside the same track.
struct EnergyLoader
{
    bool active = false;
    bool hit = false;
    bool intro = false;
    float progress = 0.0f;
    float flash = 0.0f;
    float seed = 0.0f;
    float phase = 0.0f;
    bool moving = false;
    float rms = 0.0f;
    float bass = 0.0f;
    float mid = 0.0f;
    float treble = 0.0f;
    float instrument = 0.0f;
    float density = 0.0f;
    float beat = 0.0f;
    float pluck = 0.0f;
};

EnergyLoader prepare_energy_loader(const AppState &state, MpvPlayer &player,
                                   const Lyrics &lx, const AudioReactive &au,
                                   std::vector<std::string> &energy_done,
                                   std::string &energy_active_key,
                                   double &energy_hit_start,
                                   double &energy_phase, double &energy_drive,
                                   double &energy_last_pos,
                                   std::uint64_t &energy_seek_gen,
                                   float &energy_held_rms,
                                   float &energy_held_bass,
                                   float &energy_held_mid,
                                   float &energy_held_treble,
                                   float &energy_held_instrument,
                                   double &energy_inst_ref,
                                   float &energy_held_density,
                                   float &energy_held_beat,
                                   float &energy_held_pluck, double now,
                                   bool motion)
{
    EnergyLoader out;
    const double raw_pos = lyrics_visual_time(state, player);
    const double t = raw_pos - state.settings.lyrics_offset;
    const double hit_window = 0.34;

    // A seek re-arms the intro/gap loader at its new position. Seeking into a
    // gap (or back into the intro) should show the effect again, not stay
    // hidden because that region played earlier in the same track.
    const std::uint64_t seek_gen = player.seek_generation();
    if (energy_seek_gen != seek_gen)
    {
        energy_seek_gen = seek_gen;
        energy_done.clear();
        energy_active_key.clear();
        energy_hit_start = -100.0;
    }

    // Advance the wave clock only when the song actually advances. A paused,
    // stopped, buffering or seeked player gives no usable delta, so the wave
    // simply holds its current shape instead of drifting on wall time.
    double dt = 0.0;
    if (energy_last_pos >= 0.0)
    {
        dt = raw_pos - energy_last_pos;
        if (dt < 0.0 || dt > 0.25)
            dt = 0.0;
    }
    energy_last_pos = raw_pos;
    out.moving = motion && dt > 0.0;

    if (out.moving)
    {
        // There is no tempo/FFT source here. Live sink bands act as the
        // "instrumental drive": bass hits still push the low layer, but the
        // guitar/mid band and its plucked onsets carry the same weight so a
        // quiet guitar intro does not look slower than a drum-heavy one.
        energy_held_rms = au.active ? clampf(au.rms, 0.0f, 1.0f) : 0.0f;
        energy_held_bass = au.active ? clampf(au.bass, 0.0f, 1.0f) : 0.0f;
        energy_held_mid = au.active ? clampf(au.mid, 0.0f, 1.0f) : 0.0f;
        energy_held_treble = au.active ? clampf(au.treble, 0.0f, 1.0f) : 0.0f;
        const float raw_instrument =
            au.active ? clampf(au.instrument, 0.0f, 1.0f) : 0.0f;
        // Peak reference: rises quickly to a new loud section, then falls
        // slowly so a quiet guitar passage still reads as active relative to
        // the song's own level. The floor stops silence from being amplified.
        if (raw_instrument > energy_inst_ref)
            energy_inst_ref +=
                (raw_instrument - energy_inst_ref) *
                clampf((float)dt * 1.2f, 0.0f, 1.0f);
        else
            energy_inst_ref =
                std::max(0.18, energy_inst_ref - dt * 0.035);
        const float norm_instrument = clampf(
            raw_instrument / std::max(0.18, energy_inst_ref), 0.0f, 1.0f);
        energy_held_instrument +=
            (norm_instrument - energy_held_instrument) *
            clampf((float)dt * 7.0f, 0.0f, 1.0f);
        const float raw_density =
            au.active ? clampf(au.density, 0.0f, 1.0f) : 0.0f;
        energy_held_density +=
            (raw_density - energy_held_density) *
            clampf((float)dt * 8.0f, 0.0f, 1.0f);
        energy_held_beat = au.active ? clampf(au.beat, 0.0f, 1.0f) : 0.0f;
        energy_held_pluck = au.active ? clampf(au.pluck, 0.0f, 1.0f) : 0.0f;
        // Overall loudness stays only a modest input. Without this, a loud
        // vocal/drum mix always outruns a quiet acoustic intro.
        const float target =
            clampf(0.42f + 0.65f * energy_held_rms + 0.45f * energy_held_beat +
                       0.28f * energy_held_bass + 0.18f * energy_held_mid +
                       1.65f * energy_held_instrument +
                       0.85f * energy_held_pluck + 0.20f * energy_held_treble,
                   0.32f, 2.90f);
        energy_drive +=
            (target - energy_drive) * clampf((float)dt * 9.0f, 0.0f, 1.0f);
        energy_phase += dt * energy_drive;
    }
    // Held levels keep every wave amplitude and glow frozen with the song.
    out.rms = energy_held_rms;
    out.bass = energy_held_bass;
    out.mid = energy_held_mid;
    out.treble = energy_held_treble;
    out.instrument = energy_held_instrument;
    out.density = energy_held_density;
    out.beat = energy_held_beat;
    out.pluck = energy_held_pluck;
    out.phase = (float)std::fmod(energy_phase, 100000.0);

    auto consumed = [&energy_done](const std::string &key) {
        return std::find(energy_done.begin(), energy_done.end(), key) !=
               energy_done.end();
    };
    auto finish = [&](const std::string &key) {
        if (!consumed(key))
            energy_done.push_back(key);
        if (energy_active_key == key)
        {
            energy_hit_start = now;
            energy_active_key.clear();
        }
    };

    std::string loader_key;
    double progress = -1.0;

    // Intro: playback 0 -> first non-blank lyric line. Even a short intro gets
    // a loader; only an immediate first word (t <= 0) skips it.
    const int first_real = next_real_index(lx, 0);
    if (first_real >= 0 && !consumed("i:" + std::to_string(first_real)))
    {
        const double end = effective_start_time(lx, first_real);
        if (end > 0.0)
        {
            const std::string key = "i:" + std::to_string(first_real);
            if (t >= end)
            {
                out.intro = true;
                finish(key);
            }
            else if (t >= 0.0)
            {
                out.active = true;
                out.intro = true;
                loader_key = key;
                progress = t / end;
            }
        }
    }

    // Instrumental runs: one loader for the whole blank run, starting at the
    // previous real line's end (or the first blank row when no end is cached),
    // and finishing at the next real line's timestamp.
    if (!out.active)
    {
        for (int i = 0; i < (int)lx.lines.size();)
        {
            if (!is_blank_lyric(lx.lines[(std::size_t)i]))
            {
                ++i;
                continue;
            }
            const int run_start = i;
            while (i < (int)lx.lines.size() &&
                   is_blank_lyric(lx.lines[(std::size_t)i]))
                ++i;
            const int next_real = i;
            if (run_start == 0 || next_real >= (int)lx.lines.size())
                continue;

            const double blank_start = effective_start_time(lx, run_start);
            const double prev_end = effective_end_time(lx, run_start - 1);
            double start = blank_start;
            if (prev_end > 0.0 && (start < 0.0 || prev_end <= start))
                start = prev_end;
            const double end = effective_start_time(lx, next_real);
            if (start < 0.0 || end <= start || end - start < 1.0)
                continue;

            const std::string key = "g:" + std::to_string(run_start);
            if (consumed(key))
                continue;
            if (t >= end)
            {
                // The next real line is focal, so the finished gap stays
                // *above* it instead of flashing over the lyrics underneath.
                out.intro = true;
                finish(key);
                continue;
            }
            if (t >= start)
            {
                out.active = true;
                // The blank note row is the active row, and the renderer skips
                // blanks, so the *next* real line is already focal throughout
                // this gap. Anchor the live loader in the pocket above that
                // line; anchoring it below put it over the following lyric
                // and made the final flash collide there too.
                out.intro = true;
                loader_key = key;
                progress = (t - start) / (end - start);
                break;
            }
            // Still before this run: later runs cannot be current either.
            break;
        }
    }

    // Implicit instrumental breaks: many word-synced providers (Unison,
    // SimpMusic, LRCLIB) omit explicit blank rows during long guitar solos or
    // bridges. Detect real gaps >= 4.0 s between a line's true vocal end
    // (end_ms / last word end) and the next line's start so the audio-reactive
    // ring fills those pauses too.
    if (!out.active)
    {
        for (int i = 0; i + 1 < (int)lx.lines.size(); ++i)
        {
            if (is_blank_lyric(lx.lines[(std::size_t)i]) ||
                is_blank_lyric(lx.lines[(std::size_t)(i + 1)]))
                continue;
            double prev_end = lyric_end_time(lx, i);
            if (i < (int)lx.rich.size())
            {
                const RichLyricLine &rl = lx.rich[(std::size_t)i];
                if (!rl.words.empty())
                    prev_end = std::max(prev_end, rl.words.back().end_ms / 1000.0);
                if (!rl.bg_words.empty())
                    prev_end = std::max(prev_end, rl.bg_words.back().end_ms / 1000.0);
            }
            const double next_start = lyric_start_time(lx, i + 1);
            if (prev_end <= 0.0 || next_start <= prev_end || next_start - prev_end < 4.0)
                continue;
            const std::string key = "ig:" + std::to_string(i + 1);
            if (consumed(key))
                continue;
            if (t >= next_start)
            {
                out.intro = true;
                finish(key);
                continue;
            }
            if (t >= prev_end + 0.35)
            {
                out.active = true;
                out.intro = true;
                loader_key = key;
                progress = (t - (prev_end + 0.35)) / std::max(0.5, next_start - (prev_end + 0.35));
                break;
            }
            break;
        }
    }

    if (out.active)
        energy_active_key = loader_key;
    else if (now - energy_hit_start >= hit_window)
        energy_active_key.clear();

    const double hit_age = now - energy_hit_start;
    out.hit = hit_age >= 0.0 && hit_age < hit_window;
    out.progress = clampf((float)progress, 0.0f, 1.0f);
    out.flash = out.hit
                    ? clampf(1.0f - (float)(hit_age / hit_window), 0.0f, 1.0f)
                    : 0.0f;
    for (char c : loader_key)
        out.seed += (float)(unsigned char)c * 0.173f;
    out.seed = std::fmod(out.seed + 1.7f, 6.283f);
    return out;
}

constexpr float kBurstLife = 0.95f;
constexpr int kBurstSparks = 22;

// Deterministic 0..1 hash for per-spark variation.
float burst_hash(float x)
{
    float h = std::sin(x * 12.9898f + 78.233f) * 43758.5453f;
    h -= std::floor(h);
    return h;
}

// The "NOW" completion: the ring detonates outward from where it last sat.
// It owns its own clock and frozen centre, so it never follows the lyric rows
// as the pocket closes and never shrinks; everything only expands and fades.
void draw_now_burst(ImDrawList *dl, ImmersiveAnim &anim, float size,
                    float view_a, bool motion, bool &animating)
{
    if (!anim.burst_active)
        return;
    const float age = (float)(ImGui::GetTime() - anim.burst_t0);
    const float life = motion ? kBurstLife : 0.40f;
    if (age < 0.0f || age >= life)
    {
        anim.burst_active = false;
        return;
    }
    animating = true;

    const float t = age / life;
    const ImVec2 c = anim.burst_centre;
    const float R = anim.burst_radius;
    const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f));
    const ImVec4 accent_hi =
        ImGui::ColorConvertU32ToFloat4(ui_accent_text_u32());
    const ImVec4 warm_col = mix4(accent, ui_backdrop_tint(), 0.52f);
    const ImVec4 white(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 crest_hi = mix4(accent_hi, white, 0.25f);
    const float thickness = std::max(imm_px(2.5f), R * 0.11f);
    constexpr float kTau = 6.2831853f;
    // Fast detonation, long glide.
    const float e = 1.0f - std::pow(1.0f - t, 3.0f);
    const float fade = (1.0f - t) * (1.0f - t);
    const float arc_r = R * 0.90f;

    if (motion)
    {
        // White-hot flash for the first instant, then an album-tinted bloom
        // that widens and dissolves with the blast.
        const float flash = clampf(1.0f - age / 0.14f, 0.0f, 1.0f);
        soft_glow(dl, c, R * (1.30f + 1.10f * e), warm_col,
                  (0.16f * fade + 0.10f * flash) * view_a, 6,
                  circle_segs(R * 2.4f));
        soft_glow(dl, c, R * (0.70f + 0.60f * e), crest_hi,
                  0.38f * flash * flash * view_a, 4, circle_segs(R));

        // Main shock ring: starts exactly on the progress track and blows
        // outward, thinning as it disperses.
        const float r = arc_r * (1.0f + 2.1f * e);
        soft_wave_ring(dl, c, r, thickness * (1.4f + 2.8f * e), warm_col,
                       crest_hi, 0.70f * fade * view_a);
        dl->AddCircle(c, r,
                      ImGui::GetColorU32(ImVec4(crest_hi.x, crest_hi.y,
                                                crest_hi.z,
                                                0.60f * fade * view_a)),
                      circle_segs(r),
                      std::max(imm_px(1.0f), thickness * 0.75f * (1.0f - t)));

        // Two delayed echo shockwaves.
        for (int k = 1; k <= 2; ++k)
        {
            const float delay = 0.10f * (float)k;
            const float tk = clampf((age - delay) / (life - delay), 0.0f, 1.0f);
            if (tk <= 0.0f || tk >= 1.0f)
                continue;
            const float ek = 1.0f - std::pow(1.0f - tk, 2.6f);
            const float rk = arc_r * (1.0f + (1.7f - 0.35f * (float)k) * ek);
            const float fk = (1.0f - tk) * (1.0f - tk);
            soft_wave_ring(dl, c, rk, thickness * (1.1f + 1.8f * ek), warm_col,
                           mix4(accent, crest_hi, 0.5f),
                           (k == 1 ? 0.34f : 0.18f) * fk * view_a);
        }

        // Spark shards flung radially out of the ring.
        const ImVec4 spark = mix4(crest_hi, white, 0.30f);
        for (int i = 0; i < kBurstSparks; ++i)
        {
            const float h0 = burst_hash((float)i + anim.burst_seed);
            const float h1 = burst_hash((float)i * 1.7f + anim.burst_seed + 3.1f);
            const float ang = anim.burst_seed + kTau * ((float)i + 0.6f * h0) /
                                                    (float)kBurstSparks;
            const float speed = 0.75f + 0.65f * h1;
            const float ca = std::cos(ang);
            const float sa = std::sin(ang);
            const float head_d = arc_r + R * 2.3f * speed * e;
            const float len =
                thickness * (2.0f + 3.5f * speed) * (1.0f - 0.7f * t);
            const float tail_d = std::max(arc_r, head_d - len);
            const float sa_fade = std::pow(1.0f - t, 1.5f);
            const ImVec2 hp(c.x + ca * head_d, c.y + sa * head_d);
            const ImVec2 tp(c.x + ca * tail_d, c.y + sa * tail_d);
            dl->AddLine(tp, hp,
                        ImGui::GetColorU32(ImVec4(spark.x, spark.y, spark.z,
                                                  0.80f * sa_fade * view_a)),
                        std::max(imm_px(1.0f),
                                 imm_px(2.2f) * (1.0f - 0.6f * t)));
            dl->AddCircleFilled(
                hp, std::max(imm_px(0.8f), imm_px(1.8f) * (1.0f - t)),
                ImGui::GetColorU32(ImVec4(spark.x, spark.y, spark.z,
                                          0.95f * sa_fade * view_a)),
                12);
        }
    }
    else
    {
        dl->AddCircle(c, arc_r,
                      ui_with_alpha(ui_accent_text_u32(),
                                    0.70f * (1.0f - t) * view_a),
                      circle_segs(arc_r), thickness);
    }

    // NOW grows and fades in the middle of the blast rather than shrinking.
    const float label_a = 1.0f - smooth_unit(clampf(t / 0.80f, 0.0f, 1.0f));
    if (label_a > 0.002f)
    {
        const char *label = "NOW";
        const float label_s = clampf(size * 0.24f, 11.0f, 15.0f) *
                              (motion ? 1.0f + 0.45f * e : 1.0f);
        const float label_w = measure(g_ui_fonts.body, label_s, label);
        const ImVec2 lpos(c.x - label_w * 0.5f, c.y - label_s * 0.55f);
        const float o = imm_px(1.4f);
        const ImU32 glow_c = ImGui::GetColorU32(
            ImVec4(accent_hi.x, accent_hi.y, accent_hi.z,
                   0.16f * label_a * view_a));
        dl->AddText(g_ui_fonts.body, label_s, ImVec2(lpos.x - o, lpos.y),
                    glow_c, label);
        dl->AddText(g_ui_fonts.body, label_s, ImVec2(lpos.x + o, lpos.y),
                    glow_c, label);
        dl->AddText(g_ui_fonts.body, label_s, ImVec2(lpos.x, lpos.y - o),
                    glow_c, label);
        dl->AddText(g_ui_fonts.body, label_s, ImVec2(lpos.x, lpos.y + o),
                    glow_c, label);
        dl->AddText(g_ui_fonts.body, label_s, lpos,
                    ImGui::GetColorU32(ImVec4(crest_hi.x, crest_hi.y,
                                              crest_hi.z,
                                              0.96f * label_a * view_a)),
                    label);
    }
}

void draw_energy_circle(ImDrawList *dl, const EnergyLoader &loader,
                        ImmersiveAnim &anim, const ImVec2 &wp, float left,
                        float right, float center_y, float size, float view_a,
                        bool motion, bool &animating, float focal_h = 0.0f,
                        float visibility = 1.0f, bool allow_burst = true)
{
    if (!dl)
        return;
    const float vis = clampf(visibility, 0.0f, 1.0f);
    const float vis_e = ease_out(vis);

    // Loader just finished: detonate at the ring's last on-screen position.
    if (loader.hit && anim.burst_id != anim.energy_hit_start)
    {
        anim.burst_id = anim.energy_hit_start;
        if (allow_burst && anim.circle_have_centre && vis > 0.05f)
        {
            anim.burst_active = true;
            anim.burst_t0 = ImGui::GetTime();
            anim.burst_centre = anim.circle_last_centre;
            anim.burst_radius = anim.circle_last_radius;
            anim.burst_seed =
                (float)(bg_rand() & 0xFFFFu) / 65536.0f * 6.2831853f;
        }
        anim.circle_have_centre = false;
        anim.circle_init = false;
        anim.circle_drop = 0.0f;
        for (int i = 0; i < kCircleRipples; ++i)
            anim.circle_ripples[i].active = false;
    }
    draw_now_burst(dl, anim, size, view_a * vis_e, motion, animating);

    if (view_a <= 0.003f || left >= right || !loader.active || vis <= 0.002f)
    {
        if (!loader.active)
            anim.circle_have_centre = false;
        return;
    }
    const float ring_a = view_a * vis_e;
    const float vis_scale = 0.78f + 0.22f * vis_e;

    const float diameter = energy_band_height(size);
    const float radius = diameter * 0.5f;
    const float text_h = focal_h > 0.0f ? focal_h : size * 1.26f;
    // The ring always sits comfortably above the focal lyric (including
    // multi-row lines) so neither the ring nor the final "NOW" burst touches
    // the lyrics below it.
    const ImVec2 centre(wp.x + (left + right) * 0.5f,
                        wp.y + center_y - text_h * 0.5f - radius -
                            imm_px(26.0f));
    const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f));
    const ImVec4 accent_hi =
        ImGui::ColorConvertU32ToFloat4(ui_accent_text_u32());
    const ImVec4 tint = ui_backdrop_tint();
    const ImVec4 warm_col = mix4(accent, tint, 0.52f);
    const ImVec4 crest_hi =
        mix4(accent_hi, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.25f);
    const float thickness = std::max(imm_px(2.5f), radius * 0.11f);
    constexpr float kTau = 6.2831853f;
    constexpr float kTop = -1.5707963f;
    // Linear, not eased: the arc position is the real time remaining until the
    // next lyric starts.
    const float p = clampf(loader.progress, 0.0f, 1.0f);

    const bool live = motion && loader.moving;
    const float dt = clampf(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);
    const float bass = clampf(loader.bass + 0.45f * loader.beat, 0.0f, 1.0f);

    // High-band onset: the "drop". A new ripple is only born when the
    // treble/instrument energy jumps, not while a note is merely held, so
    // silence genuinely hides the effect again. A short cooldown lets a run
    // of consecutive high notes lay down overlapping wave trains.
    const float high =
        clampf(std::max(loader.treble, loader.pluck) +
                   0.28f * loader.instrument + 0.15f * loader.density,
               0.0f, 1.0f);
    if (!anim.circle_init)
    {
        anim.circle_init = true;
        anim.circle_high_prev = high;
        anim.circle_pulse = 1.0f + 0.035f * bass + 0.030f * anim.circle_drop;
    }
    if (live)
    {
        anim.circle_high_cool = std::max(0.0f, anim.circle_high_cool - dt);
        const bool rising = high > 0.24f && high > anim.circle_high_prev + 0.06f;
        if (rising && anim.circle_high_cool <= 0.0f)
        {
            CircleRipple &rp = anim.circle_ripples[anim.circle_ripple_next];
            anim.circle_ripple_next =
                (anim.circle_ripple_next + 1) % kCircleRipples;
            rp.active = true;
            rp.age = 0.0f;
            rp.strength = clampf(0.55f + 0.65f * high, 0.55f, 1.0f);
            const float tone_num = loader.treble + 0.35f * loader.pluck;
            const float tone_den = tone_num + loader.instrument + 0.05f;
            rp.tone = clampf(tone_num / tone_den, 0.0f, 1.0f);
            anim.circle_high_cool = 0.085f;
            anim.circle_drop = 1.0f;
        }
        anim.circle_drop = std::max(0.0f, anim.circle_drop - dt / 0.38f);
        for (int i = 0; i < kCircleRipples; ++i)
        {
            CircleRipple &rp = anim.circle_ripples[i];
            if (!rp.active)
                continue;
            rp.age += dt;
            if (rp.age >= kCircleRippleLife)
                rp.active = false;
        }
    }
    anim.circle_high_prev = high;

    const float pulse_target =
        motion ? (1.0f + 0.035f * bass + 0.010f * loader.beat +
                  0.030f * anim.circle_drop)
               : 1.0f;
    anim.circle_pulse +=
        (pulse_target - anim.circle_pulse) *
        (live ? 1.0f - std::exp(-dt * 7.0f) : (motion ? 0.0f : 1.0f));
    const float pulse = clampf(anim.circle_pulse, 1.0f, 1.08f);
    // Subtle physical anticipation: as the arc closes the final 10%, the ring
    // gathers inward slightly before releasing into the NOW burst.
    const float gather =
        (motion && p > 0.90f)
            ? (1.0f - 0.055f * ease_out((p - 0.90f) / 0.10f))
            : 1.0f;
    const float ring_r = radius * pulse * gather * vis_scale;
    anim.circle_last_centre = centre;
    anim.circle_last_radius = ring_r;
    anim.circle_have_centre = true;

    // Ambient album-tinted bloom behind the circle: swells with bass and
    // flares at the instant of a note drop (suppressed under reduced motion).
    const bool light_c = ui_theme_is_light();
    if (motion)
    {
        soft_glow(dl, centre, ring_r * (1.48f + 0.16f * bass), warm_col,
                  (light_c ? 0.032f : (0.055f + 0.040f * bass + 0.085f * anim.circle_drop)) * ring_a,
                  5, circle_segs(ring_r * 1.5f));
    }
    // Subtle translucent inner disc
    dl->AddCircleFilled(centre, ring_r * 0.96f,
                        ImGui::GetColorU32(ImVec4(warm_col.x, warm_col.y, warm_col.z,
                                                  (light_c ? 0.065f : 0.035f) * ring_a)),
                        circle_segs(ring_r));

    // Acoustic ripples: each drop emits one crisp crest with a soft halo and
    // two fainter trailing echoes. All perfectly round, fading with distance.
    if (motion)
    {
        const ImVec2 ds = ImGui::GetIO().DisplaySize;
        const float far_x = std::max(centre.x, ds.x - centre.x);
        const float far_y = std::max(centre.y, ds.y - centre.y);
        const float max_r =
            std::sqrt(far_x * far_x + far_y * far_y) + imm_px(48.0f);
        const float start_r = ring_r * 0.96f;
        for (int i = 0; i < kCircleRipples; ++i)
        {
            const CircleRipple &rp = anim.circle_ripples[i];
            if (!rp.active)
                continue;
            const float t = clampf(rp.age / kCircleRippleLife, 0.0f, 1.0f);
            const float ease = 1.0f - std::pow(1.0f - t, 2.4f);
            const float r = start_r + (max_r - start_r) * ease;
            const float fade = std::pow(1.0f - t, 2.2f);
            const float gap = imm_px(10.0f) + imm_px(16.0f) * rp.strength;
            const ImVec4 base_rim = mix4(warm_col, accent, rp.tone);
            const ImVec4 base_crest =
                mix4(accent, crest_hi, 0.35f + 0.45f * rp.tone);
            for (int k = 0; k < 3; ++k)
            {
                const float rr = r - (float)k * gap;
                if (rr < start_r)
                    continue;
                const float trail = k == 0 ? 1.0f : (k == 1 ? 0.45f : 0.20f);
                const float peak = (light_c ? 0.18f : 0.28f) * rp.strength * fade * trail * ring_a;
                if (peak <= 0.002f)
                    continue;
                const float disperse = 1.0f + 0.85f * t;
                const float band =
                    std::max(imm_px(6.0f),
                             thickness * (1.15f + 0.85f * rp.strength)) *
                    disperse * (k == 0 ? 1.0f : 0.82f);
                const ImVec4 rim_c =
                    k == 0 ? base_rim : mix4(warm_col, base_rim, 0.5f);
                const ImVec4 crest_c =
                    k == 0 ? base_crest : mix4(base_rim, base_crest, 0.55f);
                soft_wave_ring(dl, centre, rr, band, rim_c, crest_c, peak);
                if (k == 0)
                {
                    dl->AddCircle(
                        centre, rr + band * 0.12f,
                        ImGui::GetColorU32(ImVec4(crest_c.x, crest_c.y,
                                                  crest_c.z, peak * 0.85f)),
                        circle_segs(rr), imm_px(1.0f));
                }
            }
        }
    }

    // Precision studio dial: 12 radial ticks that illuminate as the clockwise
    // progress arc sweeps past each marker.
    const float arc_r = ring_r * 0.90f;
    const int arc_segs = circle_segs(arc_r);
    {
        const float tick_outer = arc_r - thickness * 0.85f;
        const float tick_inner = tick_outer - std::max(imm_px(3.2f), radius * 0.09f);
        for (int tk = 0; tk < 12; ++tk)
        {
            const float frac_tk = (float)tk / 12.0f;
            const float ang = kTop + kTau * frac_tk;
            const bool passed = p >= frac_tk;
            const float ta = passed ? (light_c ? 0.62f : 0.55f) : (light_c ? 0.18f : 0.14f);
            const ImVec4 tc = passed ? crest_hi : warm_col;
            dl->AddLine(
                ImVec2(centre.x + std::cos(ang) * tick_inner,
                       centre.y + std::sin(ang) * tick_inner),
                ImVec2(centre.x + std::cos(ang) * tick_outer,
                       centre.y + std::sin(ang) * tick_outer),
                ImGui::GetColorU32(ImVec4(tc.x, tc.y, tc.z, ta * ring_a)),
                passed ? imm_px(1.35f) : imm_px(1.0f));
        }
    }

    // Counter-rotating harmonic inner orbital arc (active only during live
    // playback with motion enabled) for kinetic musical depth.
    if (live)
    {
        const float now_s = (float)ImGui::GetTime();
        const float orb_r = arc_r * (0.64f + 0.03f * bass);
        const float orb_a0 = kTop - std::fmod(now_s * 1.15f, kTau);
        const float orb_span = kTau * (0.24f + 0.14f * (0.5f + 0.5f * std::sin(now_s * 1.9f)));
        draw_luminous_arc(dl, centre, orb_r, orb_a0, orb_a0 + orb_span,
                          std::max(imm_px(1.3f), thickness * 0.42f),
                          warm_col, crest_hi,
                          (light_c ? 0.42f : (0.34f + 0.24f * loader.beat + 0.20f * anim.circle_drop)) * ring_a);
    }

    // Glass track (outer hairline + soft track ring) under the progress arc.
    dl->AddCircle(centre, arc_r + thickness * 0.78f,
                  ImGui::GetColorU32(ImVec4(warm_col.x, warm_col.y, warm_col.z,
                                            (light_c ? 0.20f : 0.12f) * ring_a)),
                  arc_segs, imm_px(1.0f));
    dl->AddCircle(centre, arc_r, ui_accent_u32((light_c ? 0.20f : 0.14f) * ring_a), arc_segs,
                  thickness);
    if (p > 0.001f)
    {
        const float head = kTop + kTau * p;
        // Soft glow ribbon behind the arc, then the crisp ribbon on top.
        if (motion)
            draw_luminous_arc(dl, centre, arc_r, kTop, head, thickness * 2.8f,
                              warm_col, accent_hi, (light_c ? 0.14f : 0.20f) * ring_a);
        draw_luminous_arc(dl, centre, arc_r, kTop, head, thickness,
                          mix4(warm_col, accent_hi, 0.50f), crest_hi,
                          0.98f * ring_a);
        // Rounded 12-o'clock origin anchor cap
        const ImVec2 origin_pt(centre.x + std::cos(kTop) * arc_r,
                               centre.y + std::sin(kTop) * arc_r);
        dl->AddCircleFilled(origin_pt, thickness * 0.48f,
                            ImGui::GetColorU32(ImVec4(warm_col.x, warm_col.y, warm_col.z,
                                                      0.82f * ring_a)),
                            16);
        // Bright leading comet trail over the final 22 degrees of the sweep
        const float tail_span = std::min(kTau * p, 0.38f);
        if (tail_span > 0.02f)
            draw_luminous_arc(dl, centre, arc_r, head - tail_span, head,
                              thickness * 1.18f, accent_hi, ImVec4(1.0f, 1.0f, 1.0f, 1.0f),
                              (light_c ? 0.55f : 0.72f) * ring_a);
        // Round head cap with crisp specular spark
        const ImVec2 tip(centre.x + std::cos(head) * arc_r,
                         centre.y + std::sin(head) * arc_r);
        if (motion)
        {
            soft_glow(dl, tip, thickness * (2.6f + 0.7f * bass), warm_col,
                      (0.26f + 0.18f * loader.beat) * ring_a, 4, 32);
            soft_glow(dl, tip, thickness * (1.4f + 0.35f * bass), crest_hi,
                      (0.38f + 0.16f * loader.beat) * ring_a, 3, 32);
        }
        dl->AddCircleFilled(
            tip, thickness * 0.58f,
            ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.98f * ring_a)),
            24);
    }

    // Breathing harmonic core + concentric resonance ring
    const float core = radius * vis_scale *
                       (0.090f + (motion ? (0.028f * loader.beat + 0.018f * loader.pluck +
                                            0.055f * anim.circle_drop)
                                         : 0.0f)) *
                       pulse;
    if (motion)
    {
        soft_glow(dl, centre, core * (3.6f + 1.0f * anim.circle_drop), warm_col,
                  (0.18f + 0.16f * bass + 0.26f * anim.circle_drop) * ring_a, 4,
                  40);
        const float res_r = core * (2.15f + 0.45f * loader.beat + 0.60f * anim.circle_drop);
        dl->AddCircle(centre, res_r,
                      ImGui::GetColorU32(ImVec4(crest_hi.x, crest_hi.y, crest_hi.z,
                                                (0.24f + 0.30f * anim.circle_drop) * ring_a)),
                      32, imm_px(1.1f));
    }
    dl->AddCircleFilled(
        centre, core,
        ImGui::GetColorU32(ImVec4(crest_hi.x, crest_hi.y, crest_hi.z,
                                  (0.45f + (motion ? (0.24f * loader.beat + 0.36f * anim.circle_drop) : 0.0f)) *
                                      ring_a)),
        32);

    if (motion && loader.moving)
        animating = true;
}

} // namespace

// Shared by the immersive lyrics takeover and video theater mode: the floating
// transport/seek dock. `ca` is the effective dock opacity (0..1); `lx` is
// optional and, when provided, enables the seek-bar lyric preview.
void draw_immersive_playback_dock(AppState &state, MpvPlayer &player, float ca,
                                  bool motion, const Lyrics *lx)
{
    if (ca <= 0.003f)
        return;
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float w = std::max(1.0f, ws.x);
    const float h = std::max(1.0f, ws.y);
    const AppLayout l = ui_compute_layout(state, io);
    const float pad = std::max(imm_px(24.0f), std::min(w, h) * 0.045f);
    const Track display = lyrics_display_track(state);
    const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f));
    const AudioReactive &au = ui_audio_levels();
    const float energy = clampf(au.rms, 0.0f, 1.0f);
    const bool reactive = au.active && energy > 0.008f && motion;
    static float s_seek = -1.0f;

    // ---- Floating Liquid-Glass Control Dock ----
    const bool fading = state.crossfade_active;
    const bool show_incoming = fading && state.crossfade_progress >= 0.5f;
    float current = (float)lyrics_visual_time(state, player);
    float duration = show_incoming ? (float)state.crossfade_duration
                                   : (float)player.cached_duration();
    if (current < 0.0f)
        current = 0.0f;
    if (duration < 0.0f)
        duration = 0.0f;
    const bool have_dur = duration > 0.0f;
    const PlaybackTimeline timeline =
        fading ? PlaybackTimeline{} : ui_playback_timeline(state, player);

    const float dock_w =
        std::min(std::max(imm_px(120.0f), w - pad * 2.0f),
                 imm_px(760.0f));
    const float dock_h = imm_px(100.0f);
    const ImVec2 dp0(wp.x + (w - dock_w) * 0.5f,
                     wp.y + h - pad - l.bottom_safe - dock_h);
    const ImVec2 dp1(dp0.x + dock_w, dp0.y + dock_h);
    draw_app_bar_surface(dl, dp0, dp1, imm_px(22.0f), ca);

    const float inner_pad = imm_px(22.0f);
    const float bar_w = std::max(40.0f, dock_w - inner_pad * 2.0f);
    const float bar_x = dp0.x + inner_pad;
    const float time_s = 12.0f;
    const float bar_y = dp0.y + imm_px(22.0f);
    const float time_y = bar_y + imm_px(10.0f);
    const float ctrl_y = dp0.y + imm_px(64.0f);

    // Seek bar with subtle hover thickening and luminous tip.
    const float frac = have_dur ? clampf(current / duration, 0.0f, 1.0f) : 0.0f;
    bool seek_hov = false;
    bool seek_act = false;
    if (ca > 0.15f && have_dur)
    {
        ImGui::SetCursorScreenPos(ImVec2(bar_x, bar_y - imm_px(10.0f)));
        ImGui::InvisibleButton("##lyrics_immersive_seek",
                               ImVec2(bar_w, imm_px(22.0f)));
        seek_hov = ImGui::IsItemHovered();
        seek_act = ImGui::IsItemActive();
        if (fading)
        {
            s_seek = -1.0f;
            if (seek_hov)
                ImGui::SetTooltip("Seeking is unavailable during a crossfade");
        }
        else if (seek_act)
        {
            float t = clampf((io.MousePos.x - bar_x) / std::max(1.0f, bar_w),
                             0.0f, 1.0f);
            s_seek = t * duration;
            ImGui::SetTooltip("%s", fmt_time((int)s_seek).c_str());
        }
        else if (s_seek >= 0.0f)
        {
            player.seek(s_seek);
            s_seek = -1.0f;
        }
        if (seek_hov || seek_act)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    else if (s_seek >= 0.0f && !fading)
    {
        player.seek(s_seek);
        s_seek = -1.0f;
    }

    const float display_frac =
        (seek_act && s_seek >= 0.0f && have_dur)
            ? clampf(s_seek / duration, 0.0f, 1.0f)
            : frac;
    const bool dock_show_hover = (seek_hov || seek_act) && have_dur && !fading;
    const SeekHoverInfo dock_hover =
        dock_show_hover
            ? ui_seek_hover_info(timeline, io.MousePos.x, bar_x, bar_w,
                                 (double)duration, seek_act, (double)s_seek)
            : SeekHoverInfo{};
    const float bar_h = (seek_hov || seek_act) ? imm_px(5.5f) : imm_px(4.0f);
    const float bar_cy = bar_y;
    dl->AddRectFilled(
        ImVec2(bar_x, bar_cy - bar_h * 0.5f),
        ImVec2(bar_x + bar_w, bar_cy + bar_h * 0.5f),
        ui_with_alpha(ui_overlay_u32(0.16f), ca), bar_h * 0.5f);
    ui_seek_draw_buffered_ranges(dl, timeline, bar_x, bar_cy, bar_w, bar_h, ca,
                                 bar_h * 0.5f);
    if (display_frac > 0.0f)
    {
        const float tip_x = bar_x + bar_w * display_frac;
        dl->AddRectFilled(
            ImVec2(bar_x, bar_cy - bar_h * 0.5f),
            ImVec2(tip_x, bar_cy + bar_h * 0.5f),
            ui_with_alpha(ui_accent_u32(1.0f), ca), bar_h * 0.5f);
        if (seek_hov || seek_act)
        {
            soft_glow(dl, ImVec2(tip_x, bar_cy), imm_px(12.0f),
                      ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f)),
                      0.28f * ca, 3, 24);
            dl->AddCircleFilled(ImVec2(tip_x, bar_cy),
                                seek_act ? imm_px(6.5f) : imm_px(5.5f),
                                ui_with_alpha(ui_accent_text_u32(), ca), 18);
        }
    }
    if (have_dur && !fading)
        ui_seek_draw_chapter_markers(dl, timeline, bar_x, bar_w, (double)duration,
                                     bar_cy, bar_h, ca,
                                     (double)(seek_act && s_seek >= 0.0f ? s_seek : current),
                                     dock_hover.time, dock_show_hover, false);
    if (dock_show_hover)
        ui_seek_draw_hover_indicator(dl, dock_hover.x, bar_cy, ca);
    // Real-time Seek Bar Lyric Preview: hovering or dragging the seek
    // bar shows the exact timestamp, chapter and lyric line at that moment
    // in a sleek compact dark tooltip above the cursor.
    if (dock_show_hover)
    {
        const float hover_sec = (float)dock_hover.time;
        std::string prev_lyric;
        if (lx && lx->synced && !lx->lines.empty())
        {
            const double q_t = (double)hover_sec - (double)state.settings.lyrics_offset;
            int match_i = lyric_line_at_time(*lx, q_t);
            while (match_i >= 0 &&
                   is_blank_lyric(lx->lines[(std::size_t)match_i]))
                --match_i;
            if (match_i >= 0)
                prev_lyric = lx->lines[(std::size_t)match_i];
        }
        ui_seek_draw_tooltip(dl, timeline, dock_hover.time, duration, dock_hover.x,
                             dp0.y, ca, prev_lyric);
    }

    // Elapsed & total duration cleanly below the seek bar ends.
    const std::string cur_s =
        fmt_time((int)((seek_act && s_seek >= 0.0f) ? s_seek : current));
    const std::string dur_s = have_dur ? fmt_time((int)duration) : "--:--";
    const float dur_w = measure(g_ui_fonts.medium, time_s, dur_s);
    dl->AddText(g_ui_fonts.medium, time_s, ImVec2(bar_x, time_y),
                ui_with_alpha(ui_text_dim_u32(), 0.94f * ca),
                cur_s.c_str());
    dl->AddText(g_ui_fonts.medium, time_s, ImVec2(bar_x + bar_w - dur_w, time_y),
                ui_with_alpha(ui_text_dim_u32(), 0.94f * ca),
                dur_s.c_str());

    // Left dock action: Like (Heart) toggle.
    if (!display.id.empty())
    {
        const bool liked = is_track_liked(state, display.id);
        const float heart_sz = imm_px(32.0f);
        const ImVec2 hc(bar_x + heart_sz * 0.5f, ctrl_y);
        ImGui::SetCursorScreenPos(
            ImVec2(hc.x - heart_sz * 0.5f, hc.y - heart_sz * 0.5f));
        ImGui::InvisibleButton("##imm_like", ImVec2(heart_sz, heart_sz));
        const ui_kbd::ItemResult h_kb = ui_kbd::item(heart_sz * 0.5f);
        const bool h_hov = ImGui::IsItemHovered() || h_kb.focused;
        const bool h_clk = ImGui::IsItemClicked() || h_kb.activated;
        if (h_hov)
        {
            dl->AddCircleFilled(hc, heart_sz * 0.5f,
                                ui_with_alpha(ui_overlay_u32(0.10f), ca), 28);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("%s", liked ? "Unlike" : "Like");
            }
        }
        ui_draw_icon(dl, UiIcon::Heart, hc, heart_sz * 0.44f,
                     ui_with_alpha(liked ? ui_accent_text_u32()
                                         : (h_hov ? ui_text_u32()
                                                  : ui_text_dim_u32()),
                                   ca),
                     liked ? 1.9f : 1.5f);
        if (h_clk)
            toggle_like(state, display);
    }

    // Transport, centred inside the floating dock (Shuffle · Prev · Play · Next · Repeat).
    const float transport = std::min(imm_px(42.0f), h * 0.065f);
    const float side = transport * 0.74f;
    const float aux = transport * 0.68f;
    const float gap = imm_px(20.0f);
    const float cx = dp0.x + dock_w * 0.5f;
    if (motion)
        soft_glow(dl, ImVec2(cx, ctrl_y), transport * 0.95f,
                  accent, (0.14f + (reactive ? 0.12f * au.beat : 0.0f)) * ca,
                  4, 32);
    const float prev_cx = cx - transport * 0.5f - gap - side * 0.5f;
    const float next_cx = cx + transport * 0.5f + gap + side * 0.5f;
    if (dock_w > imm_px(420.0f))
    {
        const float shuf_cx = prev_cx - side * 0.5f - gap - aux * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(shuf_cx - aux * 0.5f, ctrl_y - aux * 0.5f));
        ImGui::InvisibleButton("##imm_shuffle", ImVec2(aux, aux));
        const ui_kbd::ItemResult s_kb = ui_kbd::item(aux * 0.5f);
        const bool s_hov = ImGui::IsItemHovered() || s_kb.focused;
        if (s_hov)
        {
            dl->AddCircleFilled(ImVec2(shuf_cx, ctrl_y), aux * 0.5f,
                                ui_with_alpha(ui_overlay_u32(0.10f), ca), 28);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("%s", state.settings.shuffle_enabled ? "Shuffle: on" : "Shuffle: off");
            }
        }
        const ImU32 scol = state.settings.shuffle_enabled
                               ? ui_accent_text_u32()
                               : (s_hov ? ui_text_u32() : ui_text_dim_u32());
        ui_draw_icon(dl, UiIcon::Shuffle, ImVec2(shuf_cx, ctrl_y), aux * 0.42f,
                     ui_with_alpha(scol, ca), state.settings.shuffle_enabled ? 1.8f : 1.4f);
        if (ImGui::IsItemClicked() || s_kb.activated)
        {
            state.settings.shuffle_enabled = !state.settings.shuffle_enabled;
            save_settings(state.settings);
        }
    }
    draw_transport_button(state, "##imm_prev", UiIcon::Prev,
                          ImVec2(prev_cx, ctrl_y),
                          side, false, ca, "Previous");
    draw_transport_button(state, state.playing ? "##imm_pause" : "##imm_play",
                          state.playing ? UiIcon::Pause : UiIcon::Play,
                          ImVec2(cx, ctrl_y), transport, true, ca,
                          state.playing ? "Pause" : "Play");
    draw_transport_button(state, "##imm_next", UiIcon::Next,
                          ImVec2(next_cx, ctrl_y),
                          side, false, ca, "Next");
    if (dock_w > imm_px(420.0f))
    {
        const float rep_cx = next_cx + side * 0.5f + gap + aux * 0.5f;
        const UiIcon rep_ico = state.settings.repeat_mode == 2 ? UiIcon::RepeatOne : UiIcon::Repeat;
        const char *rep_tip = state.settings.repeat_mode == 0 ? "Repeat: off"
                            : state.settings.repeat_mode == 1 ? "Repeat: all"
                                                              : "Repeat: one";
        ImGui::SetCursorScreenPos(ImVec2(rep_cx - aux * 0.5f, ctrl_y - aux * 0.5f));
        ImGui::InvisibleButton("##imm_repeat", ImVec2(aux, aux));
        const ui_kbd::ItemResult r_kb = ui_kbd::item(aux * 0.5f);
        const bool r_hov = ImGui::IsItemHovered() || r_kb.focused;
        if (r_hov)
        {
            dl->AddCircleFilled(ImVec2(rep_cx, ctrl_y), aux * 0.5f,
                                ui_with_alpha(ui_overlay_u32(0.10f), ca), 28);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("%s", rep_tip);
            }
        }
        const bool rep_on = state.settings.repeat_mode != 0;
        const ImU32 rcol = rep_on ? ui_accent_text_u32()
                                  : (r_hov ? ui_text_u32() : ui_text_dim_u32());
        ui_draw_icon(dl, rep_ico, ImVec2(rep_cx, ctrl_y), aux * 0.42f,
                     ui_with_alpha(rcol, ca), rep_on ? 1.8f : 1.4f);
        if (ImGui::IsItemClicked() || r_kb.activated)
        {
            state.settings.repeat_mode = (state.settings.repeat_mode + 1) % 3;
            save_settings(state.settings);
        }
    }

    // Volume, tucked on the right side of the dock.
    const float vol_w = std::min(imm_px(118.0f), dock_w * 0.19f);
    if (dock_w > imm_px(440.0f) && vol_w > imm_px(56.0f))
    {
        const int vol = state.crossfade_active
                            ? state.crossfade_user_volume
                            : (int)player.get_property_double("volume");
        const float v01 = clampf((float)(vol < 0 ? 0 : vol) / 100.0f, 0.0f, 1.0f);
        const float icon = imm_px(17.0f);
        const float slider_w = vol_w;
        const float slider_x = bar_x + bar_w - slider_w;
        const float vx = slider_x - icon - imm_px(8.0f);
        const float vy = ctrl_y;
        ui_draw_icon(dl, UiIcon::Volume, ImVec2(vx + icon * 0.5f, vy),
                     icon, ui_with_alpha(ui_text_dim_u32(), ca), 1.5f);

        ImGui::SetCursorScreenPos(ImVec2(slider_x, vy - imm_px(10.0f)));
        ImGui::InvisibleButton("##imm_volume", ImVec2(slider_w, imm_px(20.0f)));
        const bool v_hov = ImGui::IsItemHovered();
        const bool v_act = ImGui::IsItemActive();
        if (v_hov || v_act)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (v_act)
            {
                const float t = clampf((io.MousePos.x - slider_x) /
                                           std::max(1.0f, slider_w),
                                       0.0f, 1.0f);
                state.volume_request = (int)std::lround(t * 100.0f);
            }
            ImGui::SetTooltip("%d%%", (int)std::lround(v01 * 100.0f));
        }

        const float track_h = (v_hov || v_act) ? imm_px(4.0f) : imm_px(3.0f);
        dl->AddRectFilled(ImVec2(slider_x, vy - track_h * 0.5f),
                          ImVec2(slider_x + slider_w, vy + track_h * 0.5f),
                          ui_with_alpha(ui_overlay_u32(0.16f), ca), track_h * 0.5f);
        dl->AddRectFilled(ImVec2(slider_x, vy - track_h * 0.5f),
                          ImVec2(slider_x + slider_w * v01, vy + track_h * 0.5f),
                          ui_with_alpha(ui_accent_u32(1.0f), ca), track_h * 0.5f);
        dl->AddCircleFilled(ImVec2(slider_x + slider_w * v01, vy),
                            (v_hov || v_act) ? imm_px(5.5f) : imm_px(4.2f),
                            ui_with_alpha(ui_accent_text_u32(), ca), 16);
    }
}

void draw_lyrics_immersive(AppState &state, MpvPlayer &player)
{
    static bool s_open = false;

    // Esc leaves the takeover. The app-level "back" shortcut cannot do it
    // because this view is a modal popup, which makes ui_kbd::popup_open()
    // true. Let the track context menu above it close first.
    if (s_open && !ImGui::IsPopupOpen("TrackContextMenu") &&
        ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        state.lyrics_immersive = false;
        state.repaint_requested = true;
    }

    const bool want = state.lyrics_immersive;

    if (want && !s_open)
    {
        ImGui::OpenPopup("##lyrics_immersive");
        s_open = true;
        ui_audio_start();

        const double now = ImGui::GetTime();
        g_imm = ImmersiveAnim{};
        g_imm.enter = ui_animations_enabled() ? 0.0f : 1.0f;
        g_imm.view_start = now;
        g_imm.last_input = now;
        g_imm.last_mouse = ImGui::GetIO().MousePos;
        g_imm.chrome = 1.0f;
        g_imm.chrome_init = true;
        g_imm.active = -2;
        g_imm.active_group.clear();
        if (!g_hint_done)
        {
            g_hint_done = true;
            g_hint_start = now;
        }
        ui_anim_request();
    }
    if (!s_open)
        return;
    (void)lyrics_visual_time(state, player); // one shared clock tick per frame

    ImGuiIO &io = ImGui::GetIO();
    const AppLayout l = ui_compute_layout(state, io);
    const double now = ImGui::GetTime();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);

    // Transparent window background so the app's ambient backdrop shows
    // through. We dim it with a translucent wash and add the accent spotlight
    // ourselves, which is what makes the takeover feel continuous with the
    // rest of the app.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0));

    if (ImGui::BeginPopupModal("##lyrics_immersive", nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoScrollWithMouse |
                                   ImGuiWindowFlags_NoCollapse |
                                   ImGuiWindowFlags_NoSavedSettings))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const float w = std::max(1.0f, ws.x);
        const float h = std::max(1.0f, ws.y);

        float dt = io.DeltaTime;
        if (!(dt > 0.0f) || dt > 0.1f)
            dt = 1.0f / 60.0f;

        const bool motion = ui_animations_enabled();
        bool animating = false;

        // Closing fades the takeover back to the app instead of cutting. The
        // app flips `lyrics_immersive` off on Esc/close; re-opening before the
        // fade finishes cancels it.
        if (want && g_imm.exiting)
        {
            g_imm.exiting = false;
            g_imm.exit = 0.0f;
        }
        if (!want && !g_imm.exiting)
        {
            g_imm.exiting = true;
            g_imm.exit = 0.0f;
            g_imm.last_input = now;
        }
        if (g_imm.exiting)
        {
            g_imm.exit = motion ? std::min(1.0f, g_imm.exit + dt / kViewExit) : 1.0f;
            if (motion)
                animating = true;
        }
        const float exit_a = g_imm.exiting ? (1.0f - ease_out(g_imm.exit)) : 1.0f;

        const float pad = std::max(imm_px(24.0f), std::min(w, h) * 0.045f);
        const bool split = w >= 1080.0f && w > h * 0.90f;

        // ---- Resolve the track + payload, exactly like the docked panel ----
        const Track display = lyrics_display_track(state);
        auto snap = std::atomic_load(&state.lyrics);
        const bool has_payload = snap && snap->track_id == display.id;
        const bool no_lyrics_only =
            has_payload && (snap->lyrics.none || snap->lyrics.lines.empty());

        // Smooth Zen / Focus transition (0 = split artwork + lyrics, 1 = pure cinema stage).
        const float zen_target =
            (split && !no_lyrics_only && state.settings.lyrics_immersive_zen) ? 1.0f : 0.0f;
        if (!motion)
            g_imm.zen_t = zen_target;
        else
        {
            g_imm.zen_t += (zen_target - g_imm.zen_t) * (1.0f - std::exp(-9.0f * dt));
            if (std::fabs(zen_target - g_imm.zen_t) > 0.002f)
                animating = true;
            else
                g_imm.zen_t = zen_target;
        }
        const float zen = clampf(g_imm.zen_t, 0.0f, 1.0f);

        // True symmetric optical stage geometry: the lyrics stage spans cleanly
        // between (cover right edge + gutter) and (window right edge - stage_pad),
        // so centered solo lyrics sit dead-center in the open visual space with
        // identical optical margins on left and right.
        const float stage_pad = clampf(w * 0.048f, imm_px(32.0f), imm_px(76.0f));
        const float cover_col_w = split ? clampf(w * 0.34f, imm_px(330.0f), imm_px(530.0f)) : 0.0f;
        const float split_art = split ? std::min(std::min(cover_col_w * 0.86f, h * 0.50f), imm_px(480.0f)) : 0.0f;
        const float split_col_cx = wp.x + stage_pad + split_art * 0.5f + imm_px(10.0f);
        const float cover_right_edge = split_col_cx + split_art * 0.5f;
        const float gutter = std::max(stage_pad * 1.15f, w * 0.045f);
        const float split_lyrics_left = cover_right_edge + gutter;
        const float split_lyrics_right = wp.x + w - stage_pad;
        const float zen_pad = std::max(stage_pad * 1.6f, w * 0.13f);
        const float zen_lyrics_left = wp.x + zen_pad;
        const float zen_lyrics_right = wp.x + w - zen_pad;
        const float lyrics_left = split
                                      ? (split_lyrics_left + (zen_lyrics_left - split_lyrics_left) * zen)
                                      : (wp.x + stage_pad);
        const float lyrics_right = split
                                       ? (split_lyrics_right + (zen_lyrics_right - split_lyrics_right) * zen)
                                       : (wp.x + w - stage_pad);
        const float lyrics_x = lyrics_left - wp.x;
        const float lyrics_w = std::max(imm_px(240.0f), lyrics_right - lyrics_left);
        const float max_text_w = lyrics_w;
        const float focal_y = wp.y + h * 0.435f;
        const ImVec2 focal((lyrics_left + lyrics_right) * 0.5f, focal_y);

        if (g_imm.track != display.id)
        {
            const bool had_track = !g_imm.track.empty();
            g_imm.track = display.id;
            // Loading-bar consumption is per track; seeking inside a track
            // never re-arms an intro or instrumental run.
            g_imm.energy_done.clear();
            g_imm.energy_active_key.clear();
            g_imm.energy_hit_start = -100.0;
            g_imm.energy_pocket = 0.0f;
            g_imm.energy_vis = 0.0f;
            g_imm.energy_seek_gen = player.seek_generation();
            g_imm.energy_phase = 0.0;
            g_imm.energy_drive = 0.55;
            g_imm.energy_last_pos = -1.0;
            g_imm.energy_held_rms = 0.0f;
            g_imm.energy_held_bass = 0.0f;
            g_imm.energy_held_mid = 0.0f;
            g_imm.energy_held_treble = 0.0f;
            g_imm.energy_held_instrument = 0.0f;
            g_imm.energy_inst_ref = 0.18;
            g_imm.energy_held_density = 0.0f;
            g_imm.energy_held_beat = 0.0f;
            g_imm.energy_held_pluck = 0.0f;
            if (had_track)
            {
                // Songs change while the takeover stays open. Keep the view
                // fully opaque; the cover slide and background crossfade use
                // the previous display snapshot below.
                g_imm.prev_display = g_imm.current_display;
                g_imm.prev_cover_x = g_imm.cover_x;
                g_imm.prev_cover_card = g_imm.cover_card;

                // If both tracks have no lyrics, both cards stay centred and
                // simply slide past each other. Only a centred card followed
                // by a lyrics track needs the staged left -> up -> in trip.
                bool next_known = false;
                bool next_has_lyrics = false;
                if (!display.id.empty())
                {
                    Lyrics cached;
                    if (load_lyrics_cache(display.id, cached))
                    {
                        next_known = true;
                        next_has_lyrics = cached.ok && !cached.none &&
                                          !cached.lines.empty();
                    }
                    else if (has_payload)
                    {
                        next_known = true;
                        next_has_lyrics = snap->lyrics.ok && !snap->lyrics.none &&
                                          !snap->lyrics.lines.empty();
                    }
                }
                const bool next_card = split && next_known && !next_has_lyrics;
                g_imm.switch_next_card = next_card;
                g_imm.switch_both_cards =
                    split && g_imm.prev_cover_card && next_card;
                g_imm.switch_from_center =
                    split && g_imm.prev_cover_card && !next_card;
                g_imm.enter = 1.0f;
                g_imm.switch_start = now;
                // The incoming cover normally arrives in the column first; a
                // track without lyrics glides to the centre once it lands. A
                // card-to-card change starts and stays centred.
                g_imm.cover_center = g_imm.switch_both_cards ? 1.0f : 0.0f;
                g_imm.center_goal = g_imm.cover_center;
            }
            else
            {
                g_imm.enter = motion ? 0.0f : 1.0f;
                // Opening directly on a track without lyrics: start centred
                // instead of sliding in from the empty column.
                g_imm.cover_center = (split && no_lyrics_only) ? 1.0f : 0.0f;
                g_imm.center_goal = g_imm.cover_center;
            }
            g_imm.cover_x = -1.0f;
            g_imm.view_start = now;
            g_imm.active = -2;
            g_imm.active_group.clear();
            g_imm.scroll = -1.0f;
            g_imm.scroll_vel = 0.0f;
            g_imm.manual_scroll_offset = 0.0f;
            g_imm.manual_scroll_until = -100.0;
            g_imm.trans_space_smooth = 0.0f;
            g_imm.hover_line = -1;
            g_imm.hover_alpha = 0.0f;
            g_imm.line_focus.clear();
            g_imm.pulse = 0.0f;
            g_imm.prev_text.clear();
            g_imm.prev_size = 0.0f;
            g_imm.prev_since = -100.0;
            g_imm.unsynced_scroll = 0.0f;
        }
        g_imm.current_display = display;

        if (motion && g_imm.enter < 1.0f)
        {
            g_imm.enter = std::min(1.0f, g_imm.enter + dt / kViewEnter);
            animating = true;
        }
        if (!motion)
            g_imm.enter = 1.0f;
        const float view_a = ease_out(g_imm.enter) * exit_a;
        // The lyrics payload can arrive a frame or two after the track id.
        // If a just-started centred-card exit turns out to lead to another
        // card, restart it as a centred conveyor before it has moved far.
        if (g_imm.switch_from_center && no_lyrics_only &&
            g_imm.switch_start > 0.0 && now - g_imm.switch_start < 0.12)
        {
            g_imm.switch_from_center = false;
            g_imm.switch_both_cards = true;
            g_imm.switch_next_card = true;
            g_imm.cover_center = 1.0f;
            g_imm.center_goal = 1.0f;
            g_imm.switch_start = now;
        }
        const double switch_age =
            g_imm.switch_start > 0.0 ? now - g_imm.switch_start : 1.0e9;
        double switch_total = kSwitchDur;
        float switch_p = 1.0f;
        float left_p = 1.0f;
        float out_p = 1.0f;
        float in_p = 1.0f;
        if (motion && switch_age >= 0.0)
        {
            if (g_imm.switch_from_center)
            {
                // Staged hand-off: back left, then up, then the next cover.
                switch_total = kCenterLeft + kCenterUp + kCenterIn;
                left_p = ease_in_out(clampf((float)(switch_age / kCenterLeft), 0.0f, 1.0f));
                out_p = ease_in_out(clampf(
                    (float)((switch_age - kCenterLeft) / kCenterUp), 0.0f, 1.0f));
                in_p = ease_in_out(clampf(
                    (float)((switch_age - kCenterLeft - kCenterUp) / kCenterIn),
                    0.0f, 1.0f));
            }
            else
            {
                // Column-to-column keeps the single conveyor: the old cover
                // up and the new one in from below at the same time.
                switch_total = kSwitchDur;
                out_p = in_p = ease_in_out(clampf(
                    (float)(switch_age / kSwitchDur), 0.0f, 1.0f));
            }
            switch_p = ease_in_out(clampf((float)(switch_age / switch_total), 0.0f, 1.0f));
            if (switch_age < switch_total + kLyricReveal + kLyricStagger * 8.0)
                animating = true;
        }
        const bool transitioning = switch_age < switch_total &&
                                   !g_imm.prev_display.id.empty();

        // The cache hint is only needed until the real payload arrives. If the
        // payload has lyrics, the incoming cover belongs in the column.
        if (has_payload && !no_lyrics_only)
            g_imm.switch_next_card = false;

        // Lyrics wait for the covers to finish their trip. Starting the line
        // fade during the slide painted text over the artwork.
        const bool lyric_intro = motion && switch_age >= 0.0 &&
                                 switch_age < switch_total + kLyricReveal +
                                                    kLyricStagger * 8.0;

        // A track with no lyrics shows the centred cover card. Move there only
        // after the incoming cover has finished sliding up, so the hand-off
        // reads as "slide in, then settle in the middle".
        const float center_target =
            (split && (no_lyrics_only || g_imm.switch_next_card)) ? 1.0f : 0.0f;
        if (!split)
        {
            g_imm.cover_center = 0.0f;
            g_imm.center_goal = 0.0f;
        }
        else if (!motion)
        {
            g_imm.cover_center = center_target;
            g_imm.center_goal = center_target;
        }
        else if (!transitioning || in_p > 0.90f)
        {
            if (center_target != g_imm.center_goal)
            {
                // Re-anchor so a target change mid-glide curves from wherever
                // the cover is now instead of snapping.
                g_imm.center_goal = center_target;
                g_imm.center_from = g_imm.cover_center;
                g_imm.center_start = now;
            }
            const double age = now - g_imm.center_start;
            const double glide = 0.55;
            if (age >= glide)
                g_imm.cover_center = center_target;
            else if (age >= 0.0)
            {
                g_imm.cover_center =
                    g_imm.center_from +
                    (center_target - g_imm.center_from) *
                        ease_in_out((float)(age / glide));
                animating = true;
            }
        }

        // ---- Chrome idle detection ----
        const ImVec2 mp = io.MousePos;
        if (mp.x != g_imm.last_mouse.x || mp.y != g_imm.last_mouse.y ||
            io.MouseWheel != 0.0f || ImGui::IsMouseClicked(0) ||
            ImGui::IsMouseClicked(1) || ImGui::IsMouseClicked(2))
        {
            g_imm.last_input = now;
        }
        g_imm.last_mouse = mp;

        const float chrome_target = (now - g_imm.last_input < kChromeIdle) ? 1.0f : 0.0f;
        if (!motion)
            g_imm.chrome = chrome_target;
        else
        {
            const float e = 1.0f - std::exp(-9.0f * dt);
            g_imm.chrome += (chrome_target - g_imm.chrome) * e;
            if (std::fabs(chrome_target - g_imm.chrome) > 0.002f)
                animating = true;
        }
        const float chrome_a = clampf(g_imm.chrome, 0.0f, 1.0f);
        if (chrome_a < 0.03f)
            ImGui::SetMouseCursor(ImGuiMouseCursor_None);

        // ---- Background: cover art + audio-reactive ambient blooms ----
        const ImVec4 tint = ui_backdrop_tint();
        const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f));
        const float day = clampf(ui_theme_progress(), 0.0f, 1.0f);
        const int cur_vol = state.crossfade_active
                                ? state.crossfade_user_volume
                                : (int)player.get_property_double("volume");
        ui_audio_set_volume(clampf((float)(cur_vol < 0 ? 0 : cur_vol) / 100.0f, 0.0f, 1.0f));
        const AudioReactive &au = ui_audio_levels();
        const float energy = clampf(au.rms, 0.0f, 1.0f);
        const bool reactive = au.active && energy > 0.008f && motion;

        // The real backdrop shader is painted below ImGui, so a transparent
        // takeover would show the app's panels underneath. Sample that same
        // backdrop on a coarse grid and fill it opaquely with interpolated
        // quads: smooth like the shader, but covering everything.
        if (ui_backdrop_visibility() > 0.001f)
        {
            auto opaque = [view_a](const ImVec2 &p) {
                ImVec4 c = ui_backdrop_sample(p);
                c.w = view_a; // opaque at rest, fades with the takeover
                return ui_col(c);
            };
            const int cols = 14, rows = 9;
            for (int r = 0; r < rows; ++r)
                for (int c = 0; c < cols; ++c)
                {
                    const ImVec2 p0(wp.x + w * (float)c / (float)cols,
                                    wp.y + h * (float)r / (float)rows);
                    const ImVec2 p1(wp.x + w * (float)(c + 1) / (float)cols,
                                    wp.y + h * (float)(r + 1) / (float)rows);
                    dl->AddRectFilledMultiColor(p0, p1, opaque(p0),
                                                opaque(ImVec2(p1.x, p0.y)),
                                                opaque(p1),
                                                opaque(ImVec2(p0.x, p1.y)));
                }
        }
        else
            dl->AddRectFilled(wp, ImVec2(wp.x + w, wp.y + h),
                              ui_with_alpha(ui_col(ui_c().bg), view_a));

        // Cover art, blurred and held well back so the lyrics stay the focal
        // point. This uses the full-screen (512px) blur rather than the hero
        // card's 128px one, which looks blocky when stretched over a window.
        bool have_new_bg = false;
        if (!display.thumbnail_url.empty())
        {
            const std::string hi = texture_highres_url(display.thumbnail_url, display.id);
            ui_immersive_blur_request(hi);
            GLuint blur = ui_immersive_blur_texture(hi);
            int bw = 0, bh = 0;
            bool have_blur = blur != 0 && ui_immersive_blur_size(hi, bw, bh);
            if (!have_blur && hi != display.thumbnail_url)
            {
                ui_immersive_blur_request(display.thumbnail_url);
                blur = ui_immersive_blur_texture(display.thumbnail_url);
                have_blur = blur != 0 && ui_immersive_blur_size(display.thumbnail_url, bw, bh);
            }
            if (have_blur)
            {
                float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
                const TextureInfo info{blur, bw, bh};
                if (cover_uv(info, w, h, u0, v0, u1, v1))
                {
                    have_new_bg = true;
                    const float zoom = 1.04f + (reactive ? 0.020f * au.beat +
                                                              0.008f * au.bass
                                                         : 0.0f);
                    const float cx = (u0 + u1) * 0.5f;
                    const float cy = (v0 + v1) * 0.5f;
                    const float hw = (u1 - u0) * 0.5f / zoom;
                    const float hh = (v1 - v0) * 0.5f / zoom;
                    const float drift = reactive ? 0.004f * std::sin((float)now * 0.17f)
                                                 : 0.0f;
                    const float a = (0.34f - 0.14f * day) * (0.85f + 0.35f * energy) *
                                    view_a * (transitioning ? switch_p : 1.0f);
                    dl->AddImage((ImTextureID)(intptr_t)blur, wp,
                                 ImVec2(wp.x + w, wp.y + h),
                                 ImVec2(cx - hw + drift, cy - hh),
                                 ImVec2(cx + hw + drift, cy + hh),
                                 IM_COL32(255, 255, 255,
                                          (int)(clampf(a, 0.0f, 1.0f) * 255.0f)));
                }
            }
        }

        // Morph the backdrop: the outgoing track's blurred cover fades over
        // the incoming one during the cover slide.
        if (transitioning && !g_imm.prev_display.thumbnail_url.empty())
        {
            const std::string ohi = texture_highres_url(
                g_imm.prev_display.thumbnail_url, g_imm.prev_display.id);
            ui_immersive_blur_request(ohi);
            GLuint oblur = ui_immersive_blur_texture(ohi);
            int ow = 0, oh = 0;
            bool have_old = oblur != 0 && ui_immersive_blur_size(ohi, ow, oh);
            if (!have_old && ohi != g_imm.prev_display.thumbnail_url)
            {
                ui_immersive_blur_request(g_imm.prev_display.thumbnail_url);
                oblur = ui_immersive_blur_texture(g_imm.prev_display.thumbnail_url);
                have_old = oblur != 0 &&
                           ui_immersive_blur_size(g_imm.prev_display.thumbnail_url, ow, oh);
            }
            if (have_old)
            {
                float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
                const TextureInfo info{oblur, ow, oh};
                if (cover_uv(info, w, h, u0, v0, u1, v1))
                {
                    // If the incoming blur is not ready yet, hold the outgoing
                    // one at full strength instead of fading it into the bare
                    // wash. The old alpha previously followed switch_p even
                    // while the new layer was absent, so the backdrop went
                    // blank and then popped back once the new blur landed.
                    const float old_fade = have_new_bg ? (1.0f - switch_p) : 1.0f;
                    const float a =
                        (0.34f - 0.14f * day) * old_fade * view_a;
                    dl->AddImage((ImTextureID)(intptr_t)oblur, wp,
                                 ImVec2(wp.x + w, wp.y + h), ImVec2(u0, v0),
                                 ImVec2(u1, v1),
                                 IM_COL32(255, 255, 255,
                                          (int)(clampf(a, 0.0f, 1.0f) * 255.0f)));
                }
            }
        }

        // Scrim plus a theme/cover colour blend: keeps the takeover readable in
        // both day and night themes while making the artwork feel like part of
        // the existing palette rather than a separate layer.
        dl->AddRectFilled(wp, ImVec2(wp.x + w, wp.y + h),
                          ui_with_alpha(ui_col(ui_c().bg),
                                        (0.52f + 0.14f * day) * view_a));
        dl->AddRectFilled(wp, ImVec2(wp.x + w, wp.y + h),
                          ui_with_alpha(ui_col(mix4(tint, accent, 0.25f)),
                                        0.10f * (1.0f - 0.45f * day) * view_a));

        // Centred ambient colour sampled from the artwork itself. The palette
        // is computed once when the cover is decoded; invalid bands fall back
        // to the dominant tint, and a touch of the theme accent keeps the
        // gradient in the same family as the rest of the UI.
        TextureColor palette[3];
        if (texture_cover_palette(display.thumbnail_url, palette))
        {
            const ImVec2 spots[3] = {
                ImVec2(wp.x + w * 0.28f, wp.y + focal.y * 0.94f),
                ImVec2(wp.x + w * 0.50f, wp.y + focal.y),
                ImVec2(wp.x + w * 0.72f, wp.y + focal.y * 0.94f)};
            const float radii[3] = {0.62f, 0.82f, 0.62f};
            const float peaks[3] = {0.075f, 0.105f, 0.075f};
            for (int i = 0; i < 3; ++i)
            {
                ImVec4 col = tint;
                if (palette[i].valid)
                    col = ImVec4(palette[i].r, palette[i].g, palette[i].b, 1.0f);
                col = mix4(col, accent, 0.18f);
                const float peak = peaks[i] * (1.0f - 0.35f * day) *
                                   (0.85f + 0.30f * energy) * view_a;
                soft_glow(dl, spots[i], std::min(w, h) * radii[i], col, peak);
            }
        }

        // Bloom anchors wander between the four corners, easing between them
        // and re-targeting more often as the music gets louder. When nothing
        // is playing they simply hold their last position.
        if (!g_bg.init)
        {
            for (int i = 0; i < 3; ++i)
            {
                g_bg.pos[i] = kBgCorners[g_bg.corner[i]];
                g_bg.target[i] = g_bg.pos[i];
                g_bg.next_move[i] = now + 2.0 + 1.5 * i;
            }
            g_bg.init = true;
        }

        const ImVec4 bloom_col[3] = {mix4(tint, accent, 0.22f),
                                     mix4(tint, accent, 0.48f),
                                     mix4(accent, tint, 0.35f)};
        const float move_speed = 1.1f + 2.2f * energy + 3.2f * au.beat;

        for (int i = 0; i < 3; ++i)
        {
            ImVec2 &p = g_bg.pos[i];
            ImVec2 &t = g_bg.target[i];
            if (reactive)
            {
                const float e = 1.0f - std::exp(-move_speed * dt);
                p.x += (t.x - p.x) * e;
                p.y += (t.y - p.y) * e;
                animating = true;
                const float dx = t.x - p.x;
                const float dy = t.y - p.y;
                if (now >= g_bg.next_move[i] && dx * dx + dy * dy < 0.0025f)
                {
                    int nc = (int)(bg_rand() % 4u);
                    if (nc == g_bg.corner[i])
                        nc = (nc + 1) % 4;
                    g_bg.corner[i] = nc;
                    g_bg.target[i] = kBgCorners[nc];
                    g_bg.next_move[i] = now + 1.4 + (double)(bg_rand() % 1400u) / 1000.0;
                }
            }

            const ImVec2 gc(wp.x + p.x * w, wp.y + p.y * h);
            const float base_r = std::min(w, h) * (i == 0 ? 0.70f : (i == 1 ? 0.55f : 0.46f));
            const float r = base_r * (1.0f + 0.14f * au.bass + 0.22f * au.beat);
            const float base_peak = i == 0 ? 0.15f : (i == 1 ? 0.11f : 0.085f);
            const float peak = base_peak * (0.75f + 0.75f * energy + 0.50f * au.beat) *
                               (0.70f + 0.30f * (1.0f - day));
            soft_glow(dl, gc, r, bloom_col[i], peak * view_a);
        }

        // Cinematic edge vignette: gently frames the stage so the sharp artwork
        // and focal lyric line stay grounded against bright or busy covers.
        {
            const float vig_a = (day > 0.5f ? 0.14f : 0.34f) * view_a;
            const ImU32 edge_c = ui_with_alpha(ui_col(ui_c().bg), vig_a);
            const ImU32 clear_c = ui_with_alpha(ui_col(ui_c().bg), 0.0f);
            const float vw = w * 0.16f;
            const float vh = h * 0.16f;
            dl->AddRectFilledMultiColor(wp, ImVec2(wp.x + w, wp.y + vh),
                                        edge_c, edge_c, clear_c, clear_c);
            dl->AddRectFilledMultiColor(ImVec2(wp.x, wp.y + h - vh),
                                        ImVec2(wp.x + w, wp.y + h),
                                        clear_c, clear_c, edge_c, edge_c);
            dl->AddRectFilledMultiColor(wp, ImVec2(wp.x + vw, wp.y + h),
                                        edge_c, clear_c, clear_c, edge_c);
            dl->AddRectFilledMultiColor(ImVec2(wp.x + w - vw, wp.y),
                                        ImVec2(wp.x + w, wp.y + h),
                                        clear_c, edge_c, edge_c, clear_c);
        }

        if (g_imm.pulse > 0.002f && motion)
        {
            g_imm.pulse *= std::exp(-kPulseDecay * dt);
            if (g_imm.pulse < 0.002f)
                g_imm.pulse = 0.0f;
            animating = true;
        }
        else if (!motion)
            g_imm.pulse = 0.0f;

        const float glow_r = std::min(w, h) * 0.48f;
        soft_glow(dl, focal, glow_r,
                  accent, (0.036f + g_imm.pulse * 0.050f + 0.024f * au.bass +
                           0.028f * au.beat) * view_a);
        soft_glow(dl, focal, glow_r * 0.68f,
                  accent, (0.026f + g_imm.pulse * 0.035f + 0.018f * au.mid +
                           0.022f * au.beat) * view_a);
        soft_glow(dl, focal, glow_r * 0.36f,
                  mix4(accent, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.20f),
                  (0.018f + g_imm.pulse * 0.025f + 0.014f * au.instrument) *
                      view_a);

        // ---- Covers ----
        // Split layouts keep the sharp cover on the left optical margin; Zen
        // mode smoothly glides it out so lyrics own the full canvas.
        const float column_cx = split_col_cx - imm_px(48.0f) * zen;
        const float centre_cx = wp.x + w * 0.5f;
        const float cover_x =
            split ? column_cx + (centre_cx - column_cx) * clampf(g_imm.cover_center, 0.0f, 1.0f)
                  : centre_cx;
        const bool cover_card = no_lyrics_only || g_imm.switch_next_card || !split;
        const float cover_zen_a = cover_card ? 1.0f : (1.0f - zen);
        const bool cover_visible =
            !display.id.empty() && cover_zen_a > 0.01f &&
            (split || no_lyrics_only || g_imm.switch_next_card || !has_payload ||
             !snap->lyrics.ok);
        float current_cover_bottom = 0.0f;

        // Update 18-bar symmetric hairline spectrum bars from live audio bands.
        {
            const float active_e = (state.playing && reactive) ? 1.0f : 0.0f;
            for (int b = 0; b < 18; ++b)
            {
                const float dist_c = std::fabs((float)b - 8.5f) / 8.5f; // 0 center .. 1 edge
                const float band_val =
                    dist_c < 0.34f ? (au.bass * 0.72f + au.beat * 0.38f)
                                   : (dist_c < 0.68f ? (au.mid * 0.65f + au.instrument * 0.45f)
                                                     : (au.treble * 0.55f + au.pluck * 0.50f));
                const float wave = 0.58f + 0.42f * std::sin((float)now * (3.6f + (float)(b % 5) * 0.9f) + (float)b * 0.85f);
                const float bell = 1.0f - 0.42f * dist_c * dist_c;
                const float tgt = active_e * clampf(band_val * wave * bell * 1.15f, 0.0f, 1.0f);
                const float rate = tgt > g_imm.spec_bars[b] ? 18.0f : 7.5f;
                if (!motion)
                    g_imm.spec_bars[b] = tgt;
                else
                {
                    g_imm.spec_bars[b] += (tgt - g_imm.spec_bars[b]) * (1.0f - std::exp(-rate * dt));
                    if (active_e > 0.0f || g_imm.spec_bars[b] > 0.004f)
                        animating = true;
                }
            }
        }

        static float s_cover_hover = 0.0f;
        bool cover_hovered = false;
        ImVec2 ap0(0.0f, 0.0f), ap1(0.0f, 0.0f);
        if (cover_visible)
        {
            if (cover_card)
            {
                const float s = std::min(w, h);
                const float art = std::min(s * 0.48f, std::min(w * 0.44f, 520.0f));
                ap0 = ImVec2(cover_x - art * 0.5f, focal_y - art * 0.06f - art * 0.56f);
                ap1 = ImVec2(ap0.x + art, ap0.y + art);
            }
            else
            {
                const ImVec2 cc(cover_x, wp.y + h * 0.44f);
                ap0 = ImVec2(cc.x - split_art * 0.5f, cc.y - split_art * 0.56f);
                ap1 = ImVec2(ap0.x + split_art, ap0.y + split_art);
            }
            if (!transitioning && cover_zen_a > 0.5f)
            {
                ImGui::SetCursorScreenPos(ap0);
                ImGui::InvisibleButton("##immersive_cover",
                                       ImVec2(ap1.x - ap0.x, ap1.y - ap0.y));
                cover_hovered = ImGui::IsItemHovered();
                if (cover_hovered)
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (ImGui::IsItemClicked())
                    ui_toggle_immersive_lyrics(state);
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                    ImGui::OpenPopup("TrackContextMenu");
            }
        }
        const float hover_target = cover_hovered ? 1.0f : 0.0f;
        if (!motion)
            s_cover_hover = hover_target;
        else
        {
            s_cover_hover += (hover_target - s_cover_hover) *
                             (1.0f - std::exp(-12.0f * dt));
            if (std::fabs(hover_target - s_cover_hover) > 0.005f)
                animating = true;
        }
        const float cover_bass = reactive ? au.bass : 0.0f;
        const float cover_beat = reactive ? au.beat : 0.0f;
        auto draw_cover_at = [&](const Track &t, bool card, float cx, float alpha,
                                 float y_shift, float bass, float beat,
                                 bool hint, float ht) -> float {
            if (card)
                return draw_cover_card(dl, t, ImVec2(cx, focal_y), w, h,
                                       alpha * cover_zen_a, y_shift, bass, beat, hint, ht);
            return draw_cover_column(dl, t, ImVec2(cx, wp.y + h * 0.44f), cover_col_w, h,
                                     alpha * cover_zen_a, y_shift, bass, beat, hint, ht);
        };
        if (cover_visible)
        {
            if (transitioning)
            {
                // No opacity fade: the two covers travel as one vertical strip.
                // The outgoing card leaves the top, the incoming one arrives
                // from the bottom into exactly the same place.
                const float old_x = g_imm.prev_cover_x >= 0.0f ? g_imm.prev_cover_x
                                                               : column_cx;
                // A centred card first travels back to the column while it is
                // still fully visible, then exits upward. The incoming cover
                // waits below until that exit has finished.
                const float exit_x =
                    (g_imm.switch_from_center && split)
                        ? old_x + (column_cx - old_x) * left_p
                        : old_x;
                draw_cover_at(g_imm.prev_display, g_imm.prev_cover_card, exit_x,
                              view_a, -h * out_p, 0.0f, 0.0f, false, 0.0f);
                const float in_shift = h * (1.0f - in_p);
                const float incoming_bottom =
                    draw_cover_at(display, cover_card, cover_x, view_a,
                                  in_shift, cover_bass, cover_beat, false, 0.0f);
                current_cover_bottom = incoming_bottom - in_shift;
            }
            else
                current_cover_bottom =
                    draw_cover_at(display, cover_card, cover_x, view_a, 0.0f,
                                  cover_bass, cover_beat, true, s_cover_hover);
            g_imm.cover_x = cover_x;
            g_imm.cover_card = cover_card;

            // Quiet album-accent progress hairline beneath the cover column
            // when the mouse is idle and the bottom dock has faded out.
            if (!cover_card && !transitioning && (1.0f - chrome_a) > 0.04f && cover_zen_a > 0.1f)
            {
                const bool show_in = state.crossfade_active && state.crossfade_progress >= 0.5f;
                const float cur_t = (float)lyrics_visual_time(state, player);
                const float dur_t = std::max(0.0f, show_in ? (float)state.crossfade_duration
                                                           : (float)player.cached_duration());
                if (dur_t > 0.5f)
                {
                    const float idle_a = (1.0f - chrome_a) * view_a * cover_zen_a;
                    const float pw = split_art * 0.72f;
                    const float ph = imm_px(2.5f);
                    const float px0 = cover_x - pw * 0.5f;
                    const float py = wp.y + h * 0.44f + split_art * 0.44f + imm_px(108.0f);
                    const float frac = clampf(cur_t / dur_t, 0.0f, 1.0f);
                    dl->AddRectFilled(ImVec2(px0, py), ImVec2(px0 + pw, py + ph),
                                      ui_with_alpha(ui_overlay_u32(0.14f), idle_a), ph * 0.5f);
                    if (frac > 0.0f)
                        dl->AddRectFilled(ImVec2(px0, py), ImVec2(px0 + pw * frac, py + ph),
                                          ui_with_alpha(ui_accent_text_u32(), 0.72f * idle_a), ph * 0.5f);
                    const float ts = imm_px(11.5f);
                    const std::string cs = fmt_time((int)cur_t);
                    const std::string ds = fmt_time((int)dur_t);
                    const float dw = measure(g_ui_fonts.medium, ts, ds);
                    dl->AddText(g_ui_fonts.medium, ts, ImVec2(px0, py + imm_px(6.0f)),
                                ui_with_alpha(ui_text_dim_u32(), 0.90f * idle_a), cs.c_str());
                    dl->AddText(g_ui_fonts.medium, ts, ImVec2(px0 + pw - dw, py + imm_px(6.0f)),
                                ui_with_alpha(ui_text_dim_u32(), 0.90f * idle_a), ds.c_str());
                }
            }
        }

        // ---- Lyrics ----
        ImFont *font = g_ui_fonts.semibold;
        const float user_imm_scale =
            clampf(state.settings.lyrics_immersive_scale, 0.75f, 1.35f);
        const float active_pref = clampf(h * 0.070f * user_imm_scale,
                                         26.0f, h * 0.16f);

        // Immersive keyboard shortcuts (when no context popup is open).
        if (!ImGui::IsPopupOpen("TrackContextMenu") && !io.WantTextInput)
        {
            if (ImGui::IsKeyPressed(ImGuiKey_Z, false) && split && !no_lyrics_only)
            {
                state.settings.lyrics_immersive_zen = !state.settings.lyrics_immersive_zen;
                save_settings(state.settings);
                animating = true;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_T, false))
            {
                state.settings.lyrics_immersive_translations = !state.settings.lyrics_immersive_translations;
                save_settings(state.settings);
                animating = true;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false))
            {
                state.settings.lyrics_offset =
                    clampf(std::round((state.settings.lyrics_offset - 0.1f) * 10.0f) / 10.0f, -5.0f, 5.0f);
                save_settings(state.settings);
                animating = true;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))
            {
                state.settings.lyrics_offset =
                    clampf(std::round((state.settings.lyrics_offset + 0.1f) * 10.0f) / 10.0f, -5.0f, 5.0f);
                save_settings(state.settings);
                animating = true;
            }
        }

        bool show_message = false;
        bool draw_cover = false;
        bool show_retry_action = false;
        std::string message;
        std::string message_sub;
        std::string note;
        std::string retry_label;

        if (display.id.empty())
        {
            show_message = true;
            message = "Nothing playing";
            message_sub = "Pick a song from Home or Search to open synced lyrics.";
        }
        else if (!has_payload)
        {
            draw_cover = true;
            if (state.lyrics_loading.load())
                note = "Loading lyrics from providers...";
        }
        else if (!snap->lyrics.ok)
        {
            draw_cover = true;
            note = "Could not load lyrics for this track.";
            show_retry_action = true;
            retry_label = "Retry";
        }
        else if (snap->lyrics.none || snap->lyrics.lines.empty())
        {
            draw_cover = true;
            note = "No lyrics available for this track.";
            show_retry_action = true;
            retry_label = "Refetch lyrics";
        }

        const Lyrics *lx = has_payload ? &snap->lyrics : nullptr;

        if (draw_cover)
        {
            const bool centered_cover = !split || no_lyrics_only;
            const float note_x = centered_cover ? cover_x : focal.x;
            const float dock_top_est = wp.y + h - pad - l.bottom_safe - imm_px(136.0f);
            const float ns = std::max(13.0f, std::min(16.0f, h * 0.017f));
            const float gap = imm_px(10.0f);
            const float rh = imm_px(32.0f);
            const bool have_note = !note.empty();
            const bool have_retry = show_retry_action && !retry_label.empty();
            const bool have_dots = state.lyrics_loading.load() && motion;
            const float block_h =
                (have_note ? ns * 1.35f : 0.0f) +
                (have_note && have_retry ? gap : 0.0f) +
                (have_retry ? rh : 0.0f) +
                ((have_note || have_retry) && have_dots ? gap : 0.0f) +
                (have_dots ? imm_px(10.0f) : 0.0f);
            // Centre-screen cover card now owns its title/artist/album block
            // and spectrum strip, so anchor the loading/error status *below*
            // that card instead of drawing it across the metadata text.
            float note_y;
            if (centered_cover)
            {
                const float fallback_y = focal.y + std::min(w, h) * 0.235f;
                const float card_bottom =
                    current_cover_bottom > 0.0f ? current_cover_bottom : fallback_y - imm_px(14.0f);
                note_y = card_bottom + imm_px(14.0f);
                if (note_y + block_h > dock_top_est)
                    note_y = std::max(card_bottom + imm_px(4.0f), dock_top_est - block_h);
            }
            else
            {
                note_y = std::min(focal.y, dock_top_est -
                                                 ((have_retry ? imm_px(76.0f) : imm_px(36.0f))));
            }
            float cursor_y = note_y;
            if (have_note)
            {
                const float nw = measure(g_ui_fonts.medium, ns, note);
                dl->AddText(g_ui_fonts.medium, ns,
                            ImVec2(note_x - nw * 0.5f, cursor_y),
                            ui_with_alpha(ui_text_dim_u32(), 0.88f * view_a), note.c_str());
                cursor_y += ns * 1.35f + gap;
            }
            if (have_retry && view_a > 0.25f)
            {
                const float rs = imm_px(13.0f);
                const float rw = measure(g_ui_fonts.medium, rs, retry_label) + imm_px(28.0f);
                const ImVec2 rp0(note_x - rw * 0.5f, cursor_y);
                const ImVec2 rp1(rp0.x + rw, rp0.y + rh);
                ImGui::SetCursorScreenPos(rp0);
                ImGui::InvisibleButton("##imm_state_retry", ImVec2(rw, rh));
                const ui_kbd::ItemResult rkb = ui_kbd::item(imm_px(10.0f));
                const bool rhov = ImGui::IsItemHovered() || rkb.focused;
                if (rhov)
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                dl->AddRectFilled(rp0, rp1,
                                  ui_with_alpha(ui_overlay_u32(rhov ? 0.14f : 0.07f), view_a),
                                  imm_px(10.0f));
                dl->AddRect(rp0, rp1,
                            ui_with_alpha(rhov ? ui_accent_u32(0.75f) : ui_border_u32(), view_a),
                            imm_px(10.0f), 0, imm_px(1.0f));
                dl->AddText(g_ui_fonts.medium, rs,
                            ImVec2(rp0.x + (rw - measure(g_ui_fonts.medium, rs, retry_label)) * 0.5f,
                                   rp0.y + (rh - rs) * 0.5f - imm_px(0.5f)),
                            ui_with_alpha(rhov ? ui_accent_text_u32() : ui_text_u32(), 0.95f * view_a),
                            retry_label.c_str());
                if (ImGui::IsItemClicked() || rkb.activated)
                {
                    state.lyrics_refresh_requested = true;
                    animating = true;
                }
                cursor_y += rh + gap;
            }
            if (have_dots)
            {
                const float dot_y = cursor_y + imm_px(6.0f);
                for (int i = 0; i < 3; ++i)
                {
                    const float ph = (float)now * 2.6f - (float)i * 0.6f;
                    const float a = 0.20f + 0.50f * (0.5f + 0.5f * std::sin(ph));
                    const float dx = ((float)i - 1.0f) * imm_px(14.0f);
                    dl->AddCircleFilled(ImVec2(note_x + dx, dot_y + std::sin(ph) * imm_px(2.0f)),
                                        imm_px(3.2f), ui_accent_u32(a * view_a), 14);
                }
                animating = true;
            }
        }
        else if (show_message)
        {
            TextLayout msg = layout_text(font, message, max_text_w * 0.8f,
                                         active_pref * 0.46f, 20.0f);
            draw_rows(dl, font, msg, focal,
                      ui_text_u32(), 0.90f * view_a, 1.0f, 0.0f);
            if (!message_sub.empty())
            {
                const float ss = imm_px(14.0f);
                const float sw = measure(g_ui_fonts.body, ss, message_sub);
                dl->AddText(g_ui_fonts.body, ss,
                            ImVec2(focal.x - sw * 0.5f, focal.y + msg.height * 0.5f + imm_px(16.0f)),
                            ui_with_alpha(ui_text_dim_u32(), 0.86f * view_a), message_sub.c_str());
            }
        }
        else if (!lx->synced)
        {
            // ---- Unsynced fallback: a slowly read, poem-like block ----
            float size = clampf(active_pref * 0.55f, 18.0f, 58.0f);
            const float floor_size = std::max(13.0f, size * 0.55f);
            const float block_w = max_text_w * 0.82f;

            auto build = [&](float s, float &total_h) {
                std::vector<TextRow> rows;
                for (const std::string &line : lx->lines)
                {
                    if (is_blank_lyric(line))
                    {
                        rows.push_back({std::string(), 0.0f});
                        continue;
                    }
                    TextLayout one = layout_text(font, line, block_w, s, s);
                    rows.insert(rows.end(), one.rows.begin(), one.rows.end());
                }
                total_h = (float)rows.size() * (s * 1.26f);
                return rows;
            };

            float total_h = 0.0f;
            std::vector<TextRow> rows = build(size, total_h);
            const float avail_h = h - pad * 2.0f;
            // With motion off, shrink a little first so most unsynced blocks
            // still fit without any scrolling at all.
            if (!motion)
            {
                while (total_h > avail_h && size > floor_size)
                {
                    size = std::max(floor_size, size - 2.0f);
                    rows = build(size, total_h);
                }
            }

            const float line_h = size * 1.26f;
            const bool overflow = total_h > avail_h;
            const float max_scroll = overflow ? std::max(0.0f, total_h - avail_h) : 0.0f;
            g_imm.unsynced_scroll = clampf(g_imm.unsynced_scroll, 0.0f, max_scroll);
            // Unsynced lyrics are read at the listener's pace. No timer scroll:
            // the wheel moves the block, and a change of track resets it.
            if (overflow && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
                io.MouseWheel != 0.0f)
            {
                g_imm.unsynced_scroll = clampf(
                    g_imm.unsynced_scroll - io.MouseWheel * imm_px(64.0f), 0.0f,
                    max_scroll);
                animating = true;
            }
            const float scroll = g_imm.unsynced_scroll;

            float y = overflow ? (pad - scroll) : (h - total_h) * 0.5f;
            const float edge = std::max(imm_px(42.0f), h * 0.09f);
            const float top = pad;
            const float bottom = h - pad;

            const float intro =
                lyric_intro
                    ? ease_out(clampf((float)((switch_age - switch_total) / kLyricReveal),
                                      0.0f, 1.0f))
                    : 1.0f;
            dl->PushClipRect(ImVec2(wp.x, wp.y + top), ImVec2(wp.x + w, wp.y + bottom), true);
            for (const TextRow &row : rows)
            {
                float a = view_a * 0.86f * intro;
                if (y < top + edge)
                    a *= clampf((y - top) / edge, 0.0f, 1.0f);
                if (y + line_h > bottom - edge)
                    a *= clampf((bottom - (y + line_h)) / edge, 0.0f, 1.0f);
                if (a > 0.001f && !row.text.empty())
                {
                    const float tw = measure(font, size, row.text);
                    dl->AddText(font, size, ImVec2(focal.x - tw * 0.5f, y),
                                ui_with_alpha(ui_text_dim_u32(), a), row.text.c_str());
                }
                y += line_h;
            }
            dl->PopClipRect();
        }
        else
        {
            // ---- Synced: continuous scroll through the lyric lines ----
            // Each line is drawn at its distance from the eased scroll
            // position, so the next line glides up and grows into focus
            // instead of being swapped in from a corner.
            const LyricsProgressView lead_progress =
                lyrics_current_progress(state, player, *lx);
            const std::vector<int> active_group =
                immersive_active_group(*lx, lead_progress);
            const int active = active_group.empty() ? -1 : active_group.front();
            if (g_imm.active == -2)
            {
                g_imm.active = active;
                g_imm.active_group = active_group;
                g_imm.scroll = active >= 0 ? (float)active : 0.0f;
                g_imm.active_since = now;
                if (active >= 0)
                    g_imm.pulse = motion ? 1.0f : 0.0f;
            }
            else if (active_group != g_imm.active_group)
            {
                g_imm.active = active;
                g_imm.active_group = active_group;
                g_imm.active_since = now;
                if (motion && active >= 0)
                    g_imm.pulse = 1.0f;
            }

            const bool preview = active_group.empty();
            int center_idx = active;
            if (center_idx < 0 || center_idx >= (int)lx->lines.size() ||
                is_blank_lyric(lx->lines[center_idx]))
                center_idx = next_nonempty_index(*lx, center_idx < 0 ? 0 : center_idx);
            auto is_active_line = [&active_group](int i) {
                return std::find(active_group.begin(), active_group.end(), i) !=
                       active_group.end();
            };

            if (center_idx >= 0)
            {
                // Manual mouse-wheel scrub in synced immersive mode: lets the
                // listener peek ahead or behind, then glides cleanly back to
                // the live vocal after 3.5 s of wheel inactivity.
                const bool over_lyrics_pane =
                    mp.x >= wp.x + lyrics_x && mp.x <= wp.x + w &&
                    mp.y >= wp.y && mp.y <= wp.y + h;
                if (over_lyrics_pane && io.MouseWheel != 0.0f && !transitioning)
                {
                    g_imm.manual_scroll_offset -= io.MouseWheel * 1.15f;
                    const float min_off = -(float)center_idx;
                    const float max_off = (float)std::max(0, (int)lx->lines.size() - 1 - center_idx);
                    g_imm.manual_scroll_offset = clampf(g_imm.manual_scroll_offset, min_off, max_off);
                    g_imm.manual_scroll_until = now + 3.5;
                    animating = true;
                }
                if (now > g_imm.manual_scroll_until && std::fabs(g_imm.manual_scroll_offset) > 0.001f)
                {
                    if (!motion)
                        g_imm.manual_scroll_offset = 0.0f;
                    else
                    {
                        g_imm.manual_scroll_offset *= std::exp(-7.5f * dt);
                        if (std::fabs(g_imm.manual_scroll_offset) < 0.005f)
                            g_imm.manual_scroll_offset = 0.0f;
                        else
                            animating = true;
                    }
                }
                const float scroll_target = clampf(
                    (float)center_idx + g_imm.manual_scroll_offset,
                    0.0f, (float)std::max(0, (int)lx->lines.size() - 1));

                // Critically-damped harmonic spring toward the target line:
                // immediate ease-out response with zero sluggishness and zero
                // artificial bounce, plus smooth velocity for cascade stagger.
                if (!motion || g_imm.scroll < 0.0f)
                {
                    g_imm.scroll = scroll_target;
                    g_imm.scroll_vel = 0.0f;
                }
                else
                {
                    const float omega = 9.4f;
                    const float x0 = g_imm.scroll - scroll_target;
                    const float v0 = g_imm.scroll_vel;
                    const float exp_term = std::exp(-omega * dt);
                    const float c2 = v0 + omega * x0;
                    const float x1 = (x0 + c2 * dt) * exp_term;
                    const float v1 = (v0 - omega * c2 * dt) * exp_term;
                    g_imm.scroll = scroll_target + x1;
                    g_imm.scroll_vel = v1;
                    if (std::fabs(x1) < 0.0015f && std::fabs(v1) < 0.004f)
                    {
                        g_imm.scroll = scroll_target;
                        g_imm.scroll_vel = 0.0f;
                    }
                    else
                    {
                        animating = true;
                    }
                }

                // Every lyric line keeps one font size. The active line is
                // marked by colour and by the growing letter at the karaoke
                // front, not by zooming neighbours in and out.
                float uniform_size = active_pref;
                const float uniform_floor = std::max(18.0f, active_pref * 0.5f);
                {
                    const float step = std::max(1.0f, active_pref * 0.035f);
                    while (uniform_size > uniform_floor)
                    {
                        float widest = 0.0f;
                        for (int k = 0; k < (int)lx->lines.size(); ++k)
                        {
                            const bool word_line =
                                k < (int)lx->rich.size() &&
                                !lx->rich[(std::size_t)k].words.empty();
                            const std::vector<std::string> parts =
                                word_line ? std::vector<std::string>{lx->lines[(std::size_t)k]}
                                          : display_verses(lx->lines[(std::size_t)k]);
                            for (const std::string &part : parts)
                                if (!part.empty())
                                    widest = std::max(
                                        widest,
                                        measure(font, uniform_size, part));
                        }
                        if (widest <= max_text_w)
                            break;
                        uniform_size = std::max(uniform_floor, uniform_size - step);
                    }
                }

                // Translation / romanization card for the focal line. It sits
                // under the active lyric in a liquid-glass pill and has no
                // karaoke/glow pass of its own. Reserve its height in the
                // scroll pitch so it never collides with the next line.
                const std::string trans_text =
                    (!preview && center_idx < (int)lx->rich.size())
                        ? lx->rich[(std::size_t)center_idx].translation
                        : std::string();
                const std::string raw_roman =
                    (!preview && center_idx < (int)lx->rich.size())
                        ? lx->rich[(std::size_t)center_idx].romanization
                        : std::string();
                const std::string roman_text =
                    (raw_roman != lx->lines[(std::size_t)center_idx] &&
                     raw_roman != trans_text)
                        ? raw_roman
                        : std::string();
                const bool has_translation =
                    state.settings.lyrics_immersive_translations &&
                    (!trans_text.empty() || !roman_text.empty());
                TextLayout trans_lay;
                TextLayout roman_lay;
                float trans_gap = 0.0f;
                float trans_pill_h = 0.0f;
                if (has_translation)
                {
                    const float trans_size =
                        clampf(uniform_size * 0.40f, 15.0f, 28.0f);
                    const float trans_max_w = std::max(80.0f, max_text_w * 0.86f);
                    if (!roman_text.empty())
                    {
                        const float r_size = std::max(13.0f, trans_size * 0.86f);
                        roman_lay = layout_text(g_ui_fonts.body, roman_text,
                                                trans_max_w, r_size,
                                                std::max(12.0f, r_size * 0.85f));
                    }
                    if (!trans_text.empty())
                    {
                        trans_lay = layout_text(g_ui_fonts.medium, trans_text,
                                                trans_max_w, trans_size,
                                                std::max(13.0f, trans_size * 0.85f));
                    }
                    const float inner_h =
                        roman_lay.height + trans_lay.height +
                        (!roman_lay.rows.empty() && !trans_lay.rows.empty()
                             ? imm_px(4.0f)
                             : 0.0f);
                    trans_gap = imm_px(18.0f);
                    trans_pill_h = inner_h + imm_px(18.0f);
                }

                // Pre-compute chrome hit zones so lyric click-to-seek never
                // steals clicks or hovers underneath the floating dock or
                // top-right quick-controls toolbar.
                const float dock_w =
                    std::min(std::max(imm_px(120.0f), w - pad * 2.0f),
                             imm_px(760.0f));
                const float dock_h = imm_px(100.0f);
                const float dock_x0 = wp.x + (w - dock_w) * 0.5f;
                const float dock_y1 = wp.y + h - pad - l.bottom_safe;
                const float dock_y0 = dock_y1 - dock_h;
                const float close_sz = imm_px(36.0f);
                const float close_x1 = wp.x + w - pad;
                const float close_y0 = wp.y + pad * 0.62f;
                const bool over_chrome =
                    chrome_a > 0.15f &&
                    ((mp.x >= dock_x0 && mp.x <= dock_x0 + dock_w &&
                      mp.y >= dock_y0 && mp.y <= dock_y1) ||
                     (mp.x >= wp.x + w * 0.35f &&
                      mp.x <= close_x1 + imm_px(4.0f) &&
                      mp.y >= close_y0 - imm_px(6.0f) &&
                      mp.y <= close_y0 + close_sz + imm_px(6.0f)));

                const EnergyLoader energy = prepare_energy_loader(
                    state, player, *lx, au, g_imm.energy_done,
                    g_imm.energy_active_key, g_imm.energy_hit_start,
                    g_imm.energy_phase, g_imm.energy_drive,
                    g_imm.energy_last_pos, g_imm.energy_seek_gen,
                    g_imm.energy_held_rms,
                    g_imm.energy_held_bass, g_imm.energy_held_mid,
                    g_imm.energy_held_treble, g_imm.energy_held_instrument,
                    g_imm.energy_inst_ref, g_imm.energy_held_density,
                    g_imm.energy_held_beat, g_imm.energy_held_pluck,
                    now, motion);

                // Style 2 turns the whole intro/gap effect off: no rail, no
                // animation, and no extra row spacing for a hidden loader.
                const bool effects_enabled =
                    state.settings.lyrics_effect_style != 1;
                const bool want_pocket =
                    effects_enabled && (energy.active || energy.hit);
                if (!effects_enabled)
                    g_imm.energy_pocket = 0.0f;
                if (want_pocket)
                    g_imm.energy_pocket = 1.0f;
                else if (!motion)
                    g_imm.energy_pocket = 0.0f;
                else if (g_imm.energy_pocket > 0.0f)
                {
                    // Let the row spacing settle after the completion flash
                    // instead of snapping shut the instant the loader exits.
                    g_imm.energy_pocket =
                        std::max(0.0f, g_imm.energy_pocket - dt / 0.20f);
                    animating = true;
                }

                const int last_active_idx =
                    (!preview && !active_group.empty()) ? active_group.back()
                                                        : center_idx;
                const float active_h =
                    (center_idx >= 0 && center_idx < (int)lx->lines.size())
                        ? lyric_line_layout(*lx, center_idx, font, max_text_w,
                                            uniform_size)
                              .height
                        : uniform_size * 1.26f;

                const float trans_space_target =
                    has_translation ? (trans_gap + trans_pill_h + imm_px(22.0f)) : 0.0f;
                if (!motion)
                    g_imm.trans_space_smooth = trans_space_target;
                else
                {
                    g_imm.trans_space_smooth +=
                        (trans_space_target - g_imm.trans_space_smooth) *
                        (1.0f - std::exp(-11.0f * dt));
                    if (std::fabs(trans_space_target - g_imm.trans_space_smooth) > 0.25f)
                        animating = true;
                    else
                        g_imm.trans_space_smooth = trans_space_target;
                }

                // Detect multi-singer duet tracks upfront so every line wraps
                // to its exact rail width (duet v1/v2 = 85%, solo = 94%).
                bool has_duet = false;
                {
                    std::string first_ag;
                    for (const auto &rl : lx->rich)
                    {
                        if (rl.agent.empty())
                            continue;
                        if (first_ag.empty())
                            first_ag = rl.agent;
                        else if (rl.agent != first_ag)
                        {
                            has_duet = true;
                            break;
                        }
                    }
                }
                auto line_alignment_for = [&](int idx) -> int {
                    if (has_duet && idx >= 0 && idx < (int)lx->rich.size())
                    {
                        const std::string &ag = lx->rich[(std::size_t)idx].agent;
                        if (ag == "v1" || ag == "v3")
                            return -1;
                        if (ag == "v2" || ag == "v2000" || (!ag.empty() && ag[0] == 'o'))
                            return 1;
                        return 0; // v1000 / shared chorus centered
                    }
                    switch (state.settings.lyrics_immersive_align)
                    {
                    case 1: return -1; // Editorial left
                    case 2: return 1;  // Editorial right
                    default: return 0; // Centered stage
                    }
                };
                auto line_wrap_width_for = [&](int align) -> float {
                    if (has_duet && align != 0)
                        return std::max(imm_px(180.0f), max_text_w * 0.84f);
                    return std::max(imm_px(200.0f), max_text_w * 0.94f);
                };
                auto line_anchor_x_for = [&](int align) -> float {
                    if (align < 0)
                        return lyrics_left;
                    if (align > 0)
                        return lyrics_right;
                    return focal.x;
                };

                // Copy active lyric with 'C' hotkey
                if (!ImGui::IsPopupOpen("TrackContextMenu") && !io.WantTextInput &&
                    ImGui::IsKeyPressed(ImGuiKey_C, false) &&
                    center_idx >= 0 && center_idx < (int)lx->lines.size() &&
                    !is_blank_lyric(lx->lines[(std::size_t)center_idx]))
                {
                    std::string clip = "\"" + lx->lines[(std::size_t)center_idx] + "\"";
                    if (!display.artist.empty() || !display.title.empty())
                    {
                        clip += " - ";
                        clip += display.artist;
                        if (!display.artist.empty() && !display.title.empty())
                            clip += ", ";
                        clip += display.title;
                    }
                    ImGui::SetClipboardText(clip.c_str());
                    g_imm.copy_toast_text = "Copied lyric to clipboard";
                    g_imm.copy_toast_until = now + 2.0;
                    animating = true;
                }

                // True variable-height cumulative flow layout: every line gets
                // its exact wrapped height + echo vocal height + modular rhythm
                // gap, while the instrumental energy pocket opens strictly above
                // pocket_idx and the translation card reserves space strictly
                // below last_active_idx. Zero overlap is mathematically guaranteed.
                const int lo = std::max(0, (int)std::floor(g_imm.scroll) - 5);
                const int hi = std::min((int)lx->lines.size() - 1,
                                        (int)std::ceil(g_imm.scroll) + 5);
                const float base_row_gap = std::max(imm_px(28.0f), uniform_size * 0.64f);
                int pocket_idx = center_idx;
                if (effects_enabled && energy.active &&
                    g_imm.energy_active_key.rfind("ig:", 0) == 0)
                {
                    const int ig_next = std::atoi(g_imm.energy_active_key.c_str() + 3);
                    if (ig_next >= 0 && ig_next < (int)lx->lines.size())
                        pocket_idx = ig_next;
                }
                else if (effects_enabled && energy.active &&
                         g_imm.energy_active_key.rfind("g:", 0) == 0)
                {
                    const int run_start = std::atoi(g_imm.energy_active_key.c_str() + 2);
                    const int next_real = next_real_index(*lx, run_start);
                    if (next_real >= 0)
                        pocket_idx = next_real;
                }
                const float energy_extra =
                    g_imm.energy_pocket > 0.0f
                        ? (energy_band_height(uniform_size) + imm_px(44.0f)) *
                              smooth_unit(g_imm.energy_pocket)
                        : 0.0f;

                if (g_imm.line_focus.size() != lx->lines.size())
                    g_imm.line_focus.assign(lx->lines.size(), 0.0f);

                struct MeasuredLine
                {
                    TextLayout main_lay;
                    TextLayout bg_lay;
                    int align = 0;
                    float wrap_w = 0.0f;
                    float bg_h = 0.0f;     // total extra height below main_lay
                    float bg_size = 0.0f;
                    float total_h = 0.0f;  // main_lay.height + bg_h
                    float center_y = 0.0f; // Y center of main_lay in screen space
                };
                const int span_n = std::max(1, hi - lo + 1);
                std::vector<MeasuredLine> measured((std::size_t)span_n);
                for (int i = lo; i <= hi; ++i)
                {
                    MeasuredLine &ml = measured[(std::size_t)(i - lo)];
                    if (is_blank_lyric(lx->lines[(std::size_t)i]))
                    {
                        ml.total_h = 0.0f;
                        continue;
                    }
                    ml.align = line_alignment_for(i);
                    ml.wrap_w = line_wrap_width_for(ml.align);
                    ml.main_lay = lyric_line_layout(*lx, i, font, ml.wrap_w, uniform_size);
                    if (i < (int)lx->rich.size() && !lx->rich[(std::size_t)i].bg_text.empty())
                    {
                        ml.bg_size = std::max(imm_px(13.0f), ml.main_lay.size * 0.58f);
                        ml.bg_lay = layout_text(font, lx->rich[(std::size_t)i].bg_text,
                                                ml.wrap_w * 0.92f, ml.bg_size,
                                                ml.bg_size * 1.24f);
                        ml.bg_h = ml.bg_lay.height + imm_px(8.0f);
                    }
                    ml.total_h = ml.main_lay.height + ml.bg_h;
                }

                // Build cumulative Y positions across non-blank lines, and cleanly
                // interpolate blank rows between their non-blank neighbors so
                // scroll_anchor_y ALWAYS centers the active line dead-on focal.y.
                std::vector<float> strip_y((std::size_t)span_n, 0.0f);
                std::vector<bool> has_strip((std::size_t)span_n, false);
                {
                    float cur_bottom = 0.0f;
                    bool have_prev = false;
                    int prev_nonblank = -1;
                    for (int i = lo; i <= hi; ++i)
                    {
                        const MeasuredLine &ml = measured[(std::size_t)(i - lo)];
                        if (is_blank_lyric(lx->lines[(std::size_t)i]))
                            continue;
                        if (!have_prev)
                        {
                            strip_y[(std::size_t)(i - lo)] = 0.0f;
                            cur_bottom = ml.main_lay.height * 0.5f + ml.bg_h;
                            have_prev = true;
                        }
                        else
                        {
                            float gap = base_row_gap;
                            if (i == pocket_idx && energy_extra > 0.0f)
                                gap = std::max(gap, energy_extra);
                            if (prev_nonblank == last_active_idx && g_imm.trans_space_smooth > 0.5f)
                                gap += g_imm.trans_space_smooth;
                            const float cy = cur_bottom + gap + ml.main_lay.height * 0.5f;
                            strip_y[(std::size_t)(i - lo)] = cy;
                            cur_bottom = cy + ml.main_lay.height * 0.5f + ml.bg_h;
                        }
                        has_strip[(std::size_t)(i - lo)] = true;
                        prev_nonblank = i;
                    }
                    // Fill blank indices smoothly by linear interpolation between
                    // surrounding non-blank indices so fractional scroll stays silky.
                    for (int i = lo; i <= hi; ++i)
                    {
                        if (has_strip[(std::size_t)(i - lo)])
                            continue;
                        int pl = -1, nr = -1;
                        for (int k = i - 1; k >= lo; --k)
                            if (has_strip[(std::size_t)(k - lo)]) { pl = k; break; }
                        for (int k = i + 1; k <= hi; ++k)
                            if (has_strip[(std::size_t)(k - lo)]) { nr = k; break; }
                        if (pl >= 0 && nr >= 0)
                        {
                            const float t = (float)(i - pl) / (float)(nr - pl);
                            strip_y[(std::size_t)(i - lo)] =
                                strip_y[(std::size_t)(pl - lo)] +
                                (strip_y[(std::size_t)(nr - lo)] - strip_y[(std::size_t)(pl - lo)]) * t;
                        }
                        else if (pl >= 0)
                            strip_y[(std::size_t)(i - lo)] = strip_y[(std::size_t)(pl - lo)];
                        else if (nr >= 0)
                            strip_y[(std::size_t)(i - lo)] = strip_y[(std::size_t)(nr - lo)];
                    }
                }
                auto strip_y_at = [&](float idx) -> float {
                    const float clamped = clampf(idx, (float)lo, (float)hi);
                    const int i0 = std::clamp((int)std::floor(clamped), lo, hi);
                    const int i1 = std::clamp((int)std::ceil(clamped), lo, hi);
                    const float frac = clamped - (float)i0;
                    return strip_y[(std::size_t)(i0 - lo)] +
                           (strip_y[(std::size_t)(i1 - lo)] - strip_y[(std::size_t)(i0 - lo)]) * frac;
                };
                const float scroll_anchor_y = strip_y_at(g_imm.scroll);
                for (int i = lo; i <= hi; ++i)
                {
                    measured[(std::size_t)(i - lo)].center_y =
                        focal.y + (strip_y[(std::size_t)(i - lo)] - scroll_anchor_y);
                }

                // Drawn before the glyphs and translation card, inside the
                // pocket reserved directly above the focal lyric.
                const float lyrics_top = wp.y + pad * 0.55f + imm_px(28.0f) * chrome_a;
                const float dock_avoid = chrome_a > 0.01f ? (dock_h + imm_px(30.0f)) * chrome_a : 0.0f;
                const float lyrics_bot = wp.y + h - pad * 0.55f - l.bottom_safe - dock_avoid;
                const float lyrics_edge = std::max(imm_px(48.0f), (lyrics_bot - lyrics_top) * 0.14f);
                const bool lyrics_scrubbed = std::fabs(g_imm.manual_scroll_offset) > 0.01f;
                float energy_anchor_y = focal.y;
                float pocket_h = active_h;
                bool energy_anchor_ok = false;
                if (effects_enabled && pocket_idx >= lo && pocket_idx <= hi &&
                    !is_blank_lyric(lx->lines[(std::size_t)pocket_idx]))
                {
                    const MeasuredLine &pocket_ml = measured[(std::size_t)(pocket_idx - lo)];
                    energy_anchor_y = pocket_ml.center_y;
                    pocket_h = pocket_ml.main_lay.height;
                    // If the indicator's lyric row scrolled out of the visible
                    // viewport, hide it instead of falling back onto whatever
                    // verse happens to sit at the focal point.
                    energy_anchor_ok = energy_anchor_y >= lyrics_top &&
                                       energy_anchor_y <= lyrics_bot;
                }
                if (!effects_enabled)
                    g_imm.energy_vis = 0.0f;
                const bool energy_wanted =
                    effects_enabled && energy_anchor_ok && !lyrics_scrubbed &&
                    (energy.active || energy.hit || g_imm.burst_active);
                if (!motion)
                    g_imm.energy_vis = energy_wanted ? 1.0f : 0.0f;
                else
                {
                    const float target = energy_wanted ? 1.0f : 0.0f;
                    const float rate = target > g_imm.energy_vis ? 11.0f : 16.0f;
                    const float delta = target - g_imm.energy_vis;
                    if (std::fabs(delta) > 0.002f)
                    {
                        g_imm.energy_vis += delta * (1.0f - std::exp(-rate * dt));
                        animating = true;
                    }
                    else
                        g_imm.energy_vis = target;
                }
                if (effects_enabled)
                {
                    draw_energy_circle(dl, energy, g_imm, wp,
                                       lyrics_left - wp.x, lyrics_right - wp.x,
                                       energy_anchor_y, uniform_size, view_a, motion,
                                       animating, pocket_h, g_imm.energy_vis,
                                       energy_anchor_ok && !lyrics_scrubbed);
                }

                const double tplay = lyrics_visual_time(state, player) -
                                     state.settings.lyrics_offset;
                float active_line_bottom_y = 0.0f;
                float active_line_anchor_x = focal.x;
                int active_line_align = 0;
                float active_line_alpha = 0.0f;
                float pill_anchor_bottom_y = 0.0f;
                float pill_anchor_x = focal.x;
                int pill_anchor_align = 0;
                float pill_anchor_alpha = 0.0f;
                int hovered_this_frame = -1;
                const float clip_pad_x = imm_px(24.0f);
                // Extract harmonious secondary palette tone for duet Singer 2
                ImU32 duet_v2_col = ui_accent_text_u32();
                {
                    TextureColor pal[3];
                    if (texture_cover_palette(display.thumbnail_url, pal) && pal[2].valid)
                    {
                        const ImVec4 p2(pal[2].r, pal[2].g, pal[2].b, 1.0f);
                        const ImVec4 bright_p2 = mix4(p2, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.38f);
                        duet_v2_col = lerp_col(ui_accent_text_u32(), ui_col(bright_p2), 0.36f);
                    }
                }
                dl->PushClipRect(ImVec2(std::max(wp.x, lyrics_left - clip_pad_x), lyrics_top),
                                 ImVec2(std::min(wp.x + w, lyrics_right + clip_pad_x), lyrics_bot), true);
                for (int i = lo; i <= hi; ++i)
                {
                    if (is_blank_lyric(lx->lines[i]))
                        continue;
                    const MeasuredLine &ml = measured[(std::size_t)(i - lo)];
                    const float d = (float)i - g_imm.scroll;
                    const float dist_rate = d > 0.0f ? 0.36f : 0.46f;
                    const float focus = clampf(1.0f - std::fabs(d) * dist_rate, 0.0f, 1.0f);
                    const float f2 = focus * focus;
                    float alpha =
                        (preview ? 0.62f : 1.0f) * (0.07f + 0.93f * f2) * view_a;
                    float reveal = 1.0f;
                    if (lyric_intro)
                    {
                        const int order = std::max(0, i - center_idx);
                        reveal = ease_out(clampf(
                            (float)((switch_age - switch_total -
                                     (double)order * kLyricStagger) /
                                    kLyricReveal),
                            0.0f, 1.0f));
                        alpha *= reveal;
                    }
                    const bool is_active = !preview && is_active_line(i);
                    if (is_active)
                        alpha = std::max(alpha, view_a * reveal);

                    // Per-line smoothed optical focus: subtle 0.95x -> 1.045x scale
                    // hierarchy without ever changing wrap breaks.
                    const float lf_target = is_active ? 1.0f : 0.0f;
                    float &lf = g_imm.line_focus[(std::size_t)i];
                    if (!motion)
                        lf = lf_target;
                    else
                    {
                        lf += (lf_target - lf) * (1.0f - std::exp(-11.0f * dt));
                        if (std::fabs(lf_target - lf) > 0.004f)
                            animating = true;
                        else
                            lf = lf_target;
                    }
                    const float line_scale = 0.955f + 0.085f * lf;
                    const float soft_blur =
                        (!is_active && std::fabs(d) > 1.35f)
                            ? clampf((std::fabs(d) - 1.35f) * 0.42f, 0.0f, 1.0f)
                            : 0.0f;

                    const bool word_line =
                        i < (int)lx->rich.size() &&
                        !lx->rich[(std::size_t)i].words.empty();
                    const bool has_bg_words =
                        i < (int)lx->rich.size() &&
                        !lx->rich[(std::size_t)i].bg_words.empty();
                    const double line_end_at = effective_end_time(*lx, i);
                    double sing_end = line_end_at;
                    if (word_line)
                    {
                        const double last_word_end =
                            lx->rich[(std::size_t)i].words.back().end_ms / 1000.0;
                        if (last_word_end > sing_end)
                            sing_end = last_word_end;
                    }
                    if (has_bg_words)
                    {
                        const double last_bg_end =
                            lx->rich[(std::size_t)i].bg_words.back().end_ms / 1000.0;
                        if (last_bg_end > sing_end)
                            sing_end = last_bg_end;
                    }
                    const double handoff_end =
                        sing_end > 0.0 ? sing_end : inferred_line_end(*lx, i);
                    const bool finished =
                        !preview && handoff_end > 0.0 && tplay >= handoff_end;
                    const bool still_singing =
                        (word_line || has_bg_words) && !preview &&
                        tplay >= effective_start_time(*lx, i) &&
                        (sing_end <= 0.0 || tplay <= sing_end + 0.30);
                    if (still_singing)
                        alpha = std::max(alpha, view_a * 0.58f);

                    float glow_tail = 0.0f;
                    if ((word_line || has_bg_words) && !preview && tplay >= sing_end && d > -1.4f)
                        glow_tail = clampf((1.4f + d) / 1.4f, 0.0f, 1.0f);
                    if (glow_tail > 0.0f)
                        alpha = std::max(alpha, view_a * (0.34f + 0.21f * glow_tail));

                    float read_t = 0.0f;
                    if (!is_active && !preview && !lyric_intro)
                    {
                        read_t = clampf(-d, 0.0f, 1.0f);
                        const double line_end = inferred_line_end(*lx, i);
                        if (line_end > 0.0 && tplay > line_end)
                            read_t = std::max(
                                read_t,
                                clampf((float)((tplay - line_end) / 0.45), 0.0f, 1.0f));
                    }
                    if (!is_active && finished)
                    {
                        const float cool =
                            clampf((float)((tplay - handoff_end) / kLineSettleSec),
                                   0.0f, 1.0f);
                        alpha = std::max(alpha, view_a * (0.55f - 0.21f * cool));
                        read_t = std::max(read_t, cool);
                    }
                    else if (read_t > 0.0f)
                        alpha = std::max(alpha, view_a * 0.34f * read_t);
                    const ImU32 row_col =
                        (is_active || finished || read_t > 0.0f)
                            ? ui_accent_text_u32()
                            : ui_text_dim_u32();
                    const TextLayout &lay = ml.main_lay;
                    const float size = lay.size;
                    bool drew_words = false;
                    const int align = ml.align;
                    const float anchor_x = line_anchor_x_for(align);
                    const float stagger_y =
                        motion
                            ? clampf(-g_imm.scroll_vel * d * imm_px(5.0f),
                                     -imm_px(20.0f), imm_px(20.0f))
                            : 0.0f;
                    const ImVec2 line_anchor(
                        anchor_x,
                        ml.center_y + stagger_y + (1.0f - reveal) * imm_px(16.0f));
                    if (line_anchor.y < lyrics_top + lyrics_edge)
                        alpha *= clampf((line_anchor.y - lyrics_top) / lyrics_edge,
                                        0.0f, 1.0f);
                    if (line_anchor.y > lyrics_bot - lyrics_edge)
                        alpha *= clampf((lyrics_bot - line_anchor.y) / lyrics_edge,
                                        0.0f, 1.0f);

                    const float scaled_h = lay.height * line_scale;
                    const float scaled_bg_h = ml.bg_h * line_scale;
                    const float line_bottom_y =
                        line_anchor.y + scaled_h * 0.5f + scaled_bg_h;
                    if (i == center_idx)
                    {
                        active_line_bottom_y = line_bottom_y;
                        active_line_anchor_x = line_anchor.x;
                        active_line_align = align;
                        active_line_alpha = alpha;
                    }
                    if (i == last_active_idx)
                    {
                        pill_anchor_bottom_y = line_bottom_y;
                        pill_anchor_x = line_anchor.x;
                        pill_anchor_align = align;
                        pill_anchor_alpha = alpha;
                    }

                    // Compute exact aligned horizontal bounding box of the line
                    // for hover pills, readability scrim, and click-to-seek.
                    float widest_row = 0.0f;
                    for (const TextRow &r : lay.rows)
                        widest_row = std::max(widest_row, r.width * line_scale);
                    for (const TextRow &r : ml.bg_lay.rows)
                        widest_row = std::max(widest_row, r.width * line_scale);
                    float box_x0 = line_anchor.x - widest_row * 0.5f;
                    float box_x1 = line_anchor.x + widest_row * 0.5f;
                    if (align < 0)
                    {
                        box_x0 = line_anchor.x;
                        box_x1 = line_anchor.x + widest_row;
                    }
                    else if (align > 0)
                    {
                        box_x0 = line_anchor.x - widest_row;
                        box_x1 = line_anchor.x;
                    }

                    // Invisible-as-a-shape dark readability halo behind active
                    // text so white/bright album covers never wash out lyrics.
                    if (is_active && day < 0.5f && alpha > 0.1f && widest_row > 10.0f)
                    {
                        const ImVec2 scrim_c((box_x0 + box_x1) * 0.5f,
                                             (line_anchor.y - scaled_h * 0.5f + line_bottom_y) * 0.5f);
                        soft_glow(dl, scrim_c,
                                  std::max(widest_row * 0.58f, scaled_h * 1.4f),
                                  ImVec4(0.02f, 0.02f, 0.04f, 1.0f),
                                  0.18f * alpha * lf, 4, 36);
                    }

                    // Click-to-seek on synced lines, right-click to copy lyric,
                    // with an aligned borderless tonal pill and tabular timestamp.
                    const double line_seek_ts = lyric_start_time(*lx, i);
                    bool line_hovered = false;
                    if (!transitioning && !lyric_intro && !over_chrome &&
                        alpha > 0.06f && line_seek_ts >= 0.0)
                    {
                        const float ts_s = imm_px(11.5f);
                        const std::string ts_str = fmt_time((int)line_seek_ts);
                        const float ts_w = measure(g_ui_fonts.medium, ts_s, ts_str);
                        const float hpad_x = imm_px(18.0f);
                        const float hpad_y = imm_px(6.0f);
                        const float extra_ts = ts_w + imm_px(18.0f);
                        float hp_left = box_x0 - hpad_x;
                        float hp_right = box_x1 + hpad_x + extra_ts;
                        if (align == 0)
                        {
                            const float half_w = widest_row * 0.5f + hpad_x + extra_ts * 0.5f;
                            hp_left = line_anchor.x - half_w;
                            hp_right = line_anchor.x + half_w;
                        }
                        else if (align > 0)
                        {
                            hp_left = box_x0 - hpad_x - extra_ts;
                            hp_right = box_x1 + hpad_x;
                        }
                        const ImVec2 hp0(
                            std::max(lyrics_left - imm_px(16.0f), hp_left),
                            line_anchor.y - scaled_h * 0.5f - hpad_y);
                        const ImVec2 hp1(
                            std::min(lyrics_right + imm_px(16.0f), hp_right),
                            line_bottom_y + hpad_y);
                        if (hp1.y > lyrics_top && hp0.y < lyrics_bot &&
                            hp1.x > hp0.x + imm_px(20.0f))
                        {
                            ImGui::PushID(i);
                            ImGui::SetCursorScreenPos(hp0);
                            ImGui::InvisibleButton(
                                "##imm_lyric_seek",
                                ImVec2(hp1.x - hp0.x, hp1.y - hp0.y));
                            line_hovered = ImGui::IsItemHovered();
                            const bool line_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
                            const bool line_rclicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
                            ImGui::PopID();
                            if (line_hovered)
                                hovered_this_frame = i;
                            const float h_vis =
                                (g_imm.hover_line == i) ? g_imm.hover_alpha
                                                        : (line_hovered ? 1.0f : 0.0f);
                            if (line_hovered)
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            if (h_vis > 0.01f)
                            {
                                // True anti-slop borderless tonal hover pill:
                                // whisper-soft surface lift with zero boxy rim.
                                dl->AddRectFilled(
                                    hp0, hp1,
                                    ui_with_alpha(ui_overlay_u32(0.065f), view_a * h_vis),
                                    imm_px(14.0f));
                                const float ts_y =
                                    line_anchor.y - ts_s * 0.5f - imm_px(1.0f);
                                const float ts_x = (align > 0)
                                                       ? (hp0.x + imm_px(12.0f))
                                                       : (hp1.x - ts_w - imm_px(12.0f));
                                const bool fits_ts =
                                    (align > 0) ? (ts_x + ts_w < box_x0 - imm_px(6.0f))
                                                : (ts_x > box_x1 + imm_px(6.0f));
                                if (fits_ts)
                                {
                                    dl->AddText(
                                        g_ui_fonts.medium, ts_s,
                                        ImVec2(ts_x, ts_y),
                                        ui_with_alpha(ui_accent_text_u32(),
                                                      0.80f * view_a * h_vis),
                                        ts_str.c_str());
                                }
                            }
                            if (line_hovered && state.crossfade_active)
                                ImGui::SetTooltip(
                                    "Seeking is unavailable during a crossfade");
                            if (line_clicked && !state.crossfade_active)
                            {
                                g_imm.manual_scroll_offset = 0.0f;
                                g_imm.manual_scroll_until = -100.0;
                                player.seek(line_seek_ts +
                                            (double)state.settings.lyrics_offset);
                                animating = true;
                            }
                            if (line_rclicked)
                            {
                                std::string clip = "\"" + lx->lines[(std::size_t)i] + "\"";
                                if (!display.artist.empty() || !display.title.empty())
                                {
                                    clip += " - ";
                                    clip += display.artist;
                                    if (!display.artist.empty() && !display.title.empty())
                                        clip += ", ";
                                    clip += display.title;
                                }
                                ImGui::SetClipboardText(clip.c_str());
                                g_imm.copy_toast_text = "Copied lyric to clipboard";
                                g_imm.copy_toast_until = now + 2.0;
                                animating = true;
                            }
                        }
                    }

                    float karaoke = -1.0f;
                    float row_glow = is_active
                                         ? (0.28f + 0.42f * g_imm.pulse +
                                            (reactive ? 0.18f * au.instrument : 0.0f))
                                         : (line_hovered ? 0.22f : 0.0f);
                    float unsung_tint = 0.0f;
                    const bool progress_past =
                        lead_progress.line >= 0 && i < lead_progress.line;
                    const bool progress_active = lead_progress.line == i;
                    if (!preview && !lyric_intro)
                    {
                        const float kf =
                            progress_past
                                ? 1.0f
                                : (progress_active
                                       ? clampf(lead_progress.fill, 0.0f, 1.0f)
                                       : line_karaoke_fraction(*lx, i, tplay));
                        const float rise = clampf((1.4f + d) / 1.4f, 0.0f, 1.0f);
                        const bool sweep_after_start =
                            progress_past || tplay >= effective_start_time(*lx, i);
                        if (is_active || progress_past ||
                            (sweep_after_start && rise > 0.0f &&
                             (kf < 0.999f || finished)))
                        {
                            karaoke = kf;
                            if (!is_active && rise > 0.0f)
                            {
                                row_glow = 0.55f * rise;
                                unsung_tint = 0.65f * rise;
                                alpha = std::max(
                                    alpha, view_a * (0.34f + 0.21f * rise));
                            }
                            if (state.playing && kf < 1.0f)
                                animating = true;
                        }
                    }
                    const float draw_alpha =
                        line_hovered ? std::max(alpha, 0.94f * view_a) : alpha;
                    const float vocal_e = reactive ? clampf(au.mid * 0.6f + au.rms * 0.4f, 0.0f, 1.0f) : 0.0f;
                    const ImU32 singer_lit = (has_duet && align > 0) ? duet_v2_col : ui_accent_text_u32();
                    const ImU32 bright_row_col =
                        (is_active && !ui_theme_is_light())
                            ? lerp_col(singer_lit, IM_COL32(255, 255, 255, 255), 0.24f)
                            : ((is_active && ui_theme_is_light())
                                   ? lerp_col(singer_lit, IM_COL32(20, 18, 28, 255), 0.34f)
                                   : ((is_active || finished || read_t > 0.0f) ? singer_lit : row_col));
                    // Vocal focus edge-bar shown strictly on duet tracks to
                    // distinguish Vocal 1 (left) from Vocal 2 (right).
                    if (has_duet && lf > 0.04f && align != 0 && alpha > 0.08f)
                    {
                        const float bar_w = imm_px(3.0f);
                        const float bar_x = (align < 0)
                                                ? (lyrics_left - imm_px(16.0f))
                                                : (lyrics_right + imm_px(13.0f));
                        const float bar_y0 = line_anchor.y - scaled_h * 0.44f;
                        const float bar_y1 = line_bottom_y - imm_px(2.0f);
                        dl->AddRectFilled(ImVec2(bar_x, bar_y0),
                                          ImVec2(bar_x + bar_w, bar_y1),
                                          ui_with_alpha(singer_lit, 0.80f * lf * draw_alpha),
                                          bar_w * 0.5f);
                    }
                    if ((is_active || still_singing || glow_tail > 0.0f) &&
                        i < (int)lx->rich.size())
                        drew_words = draw_words_app(
                            dl, font, size, line_anchor, ml.wrap_w, lx->rich[(size_t)i],
                            tplay, i, lead_progress, effective_start_time(*lx, i),
                            effective_end_time(*lx, i), draw_alpha, glow_tail,
                            lay.line_h, align, line_scale, vocal_e, singer_lit);
                    if (!drew_words)
                        draw_rows(dl, font, lay, line_anchor, bright_row_col,
                                  draw_alpha, line_scale, row_glow, karaoke, unsung_tint,
                                  align, soft_blur, i, 0);
                    if (ml.bg_h > 0.0f && i < (int)lx->rich.size())
                    {
                        const RichLyricLine &rl = lx->rich[(size_t)i];
                        const ImVec2 bg_anchor(line_anchor.x,
                                               line_anchor.y + scaled_h * 0.5f +
                                                   ml.bg_lay.height * line_scale * 0.5f +
                                                   imm_px(6.0f));
                        bool drew_bg_words = false;
                        if ((is_active || still_singing || glow_tail > 0.0f) && !rl.bg_words.empty())
                        {
                            RichLyricLine bg_line;
                            bg_line.text = rl.bg_text;
                            bg_line.words = rl.bg_words;
                            bg_line.start_ms = rl.bg_words.front().start_ms;
                            bg_line.end_ms = rl.bg_words.back().end_ms;
                            const LyricsProgressView bg_progress =
                                lyrics_bg_progress(state, player, *lx, i);
                            drew_bg_words = draw_words_app(
                                dl, font, ml.bg_size, bg_anchor, ml.wrap_w * 0.92f, bg_line,
                                tplay, i, bg_progress, bg_line.start_ms / 1000.0,
                                bg_line.end_ms / 1000.0, draw_alpha * 0.90f,
                                glow_tail, ml.bg_lay.line_h, align, line_scale,
                                vocal_e, singer_lit, 1);
                        }
                        if (!drew_bg_words)
                        {
                            const ImU32 bg_col = (is_active || finished || read_t > 0.0f)
                                                     ? bright_row_col
                                                     : ui_text_dim_u32();
                            const float bg_karaoke =
                                karaoke >= 0.0f
                                    ? clampf((karaoke - 0.14f) / 0.86f, 0.0f, 1.0f)
                                    : -1.0f;
                            draw_rows(dl, font, ml.bg_lay, bg_anchor, bg_col,
                                      draw_alpha * (is_active ? 0.88f : 0.54f),
                                      line_scale, is_active ? row_glow * 0.72f : 0.0f,
                                      bg_karaoke, unsung_tint, align, soft_blur,
                                      i, 1);
                        }
                    }
                }
                dl->PopClipRect();

                // Update smooth hover pill fade (~140 ms ease-out).
                if (hovered_this_frame >= 0)
                {
                    if (g_imm.hover_line != hovered_this_frame)
                    {
                        g_imm.hover_line = hovered_this_frame;
                        g_imm.hover_alpha = motion ? 0.0f : 1.0f;
                    }
                    if (motion && g_imm.hover_alpha < 1.0f)
                    {
                        g_imm.hover_alpha = std::min(1.0f, g_imm.hover_alpha + dt / 0.14f);
                        animating = true;
                    }
                }
                else if (g_imm.hover_alpha > 0.0f)
                {
                    g_imm.hover_alpha = motion ? std::max(0.0f, g_imm.hover_alpha - dt / 0.14f) : 0.0f;
                    if (g_imm.hover_alpha > 0.0f)
                        animating = true;
                    else
                        g_imm.hover_line = -1;
                }

                // Subtle "Back to live" pill when the listener manually scrubs
                // away from the active vocal line with the mouse wheel.
                if (std::fabs(g_imm.manual_scroll_offset) > 0.35f && !transitioning)
                {
                    const float lbl_s = imm_px(12.0f);
                    const char *lbl = "Back to live";
                    const float lbl_w = measure(g_ui_fonts.medium, lbl_s, lbl);
                    const float bw = lbl_w + imm_px(28.0f);
                    const float bh = imm_px(30.0f);
                    const ImVec2 bp0(focal.x - bw * 0.5f, lyrics_top + imm_px(8.0f));
                    const ImVec2 bp1(bp0.x + bw, bp0.y + bh);
                    ImGui::SetCursorScreenPos(bp0);
                    ImGui::InvisibleButton("##imm_back_to_live", ImVec2(bw, bh));
                    const bool bhov = ImGui::IsItemHovered();
                    if (bhov)
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    draw_glass_surface(dl, bp0, bp1, bh * 0.5f, view_a * 0.95f,
                                       bhov ? 0.11f : 0.07f,
                                       bhov ? 0.16f : 0.10f, 0.25f);
                    dl->AddText(g_ui_fonts.medium, lbl_s,
                                ImVec2(focal.x - lbl_w * 0.5f,
                                       bp0.y + (bh - lbl_s) * 0.5f - imm_px(1.0f)),
                                ui_with_alpha(ui_accent_text_u32(), 0.92f * view_a),
                                lbl);
                    if (ImGui::IsItemClicked())
                    {
                        g_imm.manual_scroll_offset = 0.0f;
                        g_imm.manual_scroll_until = -100.0;
                        animating = true;
                    }
                }

                // Liquid-glass translation / romanization card anchored cleanly
                // below the exact bottom edge of last_active_idx (including its
                // echo vocal) and aligned to the exact same optical rail.
                const float anchor_bottom_y =
                    pill_anchor_bottom_y > 0.0f ? pill_anchor_bottom_y
                                                : active_line_bottom_y;
                const float anchor_x_raw =
                    pill_anchor_bottom_y > 0.0f ? pill_anchor_x
                                                : active_line_anchor_x;
                const int anchor_align =
                    pill_anchor_bottom_y > 0.0f ? pill_anchor_align
                                                : active_line_align;
                const float anchor_a =
                    pill_anchor_bottom_y > 0.0f ? pill_anchor_alpha
                                                : active_line_alpha;
                if (has_translation && anchor_bottom_y > 0.0f)
                {
                    const std::string pill_key = roman_text + "\n" + trans_text;
                    if (g_imm.trans_key != pill_key)
                    {
                        g_imm.trans_key = pill_key;
                        g_imm.trans_since = now;
                    }
                    const float tr_t = ease_out(clampf(
                        (float)((now - g_imm.trans_since) / 0.26), 0.0f, 1.0f));
                    if (tr_t < 1.0f)
                        animating = true;

                    float pill_content_w = 0.0f;
                    for (const TextRow &row : roman_lay.rows)
                        pill_content_w = std::max(
                            pill_content_w,
                            measure(g_ui_fonts.body, roman_lay.size, row.text));
                    for (const TextRow &row : trans_lay.rows)
                        pill_content_w = std::max(
                            pill_content_w,
                            measure(g_ui_fonts.medium, trans_lay.size, row.text));
                    const float pad_x = imm_px(22.0f);
                    const float pad_y = imm_px(9.0f);
                    const float both_gap =
                        (!roman_lay.rows.empty() && !trans_lay.rows.empty())
                            ? imm_px(4.0f)
                            : 0.0f;
                    const float inner_h =
                        roman_lay.height + trans_lay.height + both_gap;
                    const float pill_w =
                        std::min(max_text_w * 0.94f,
                                 std::max(imm_px(136.0f),
                                          pill_content_w + pad_x * 2.0f));
                    const float pill_h = inner_h + pad_y * 2.0f;
                    float raw_pill_x0 = anchor_x_raw - pill_w * 0.5f;
                    if (anchor_align < 0)
                        raw_pill_x0 = anchor_x_raw;
                    else if (anchor_align > 0)
                        raw_pill_x0 = anchor_x_raw - pill_w;
                    const float pill_x0 = clampf(raw_pill_x0, lyrics_left,
                                                 std::max(lyrics_left, lyrics_right - pill_w));
                    const float pill_cx = pill_x0 + pill_w * 0.5f;
                    const float slide = (1.0f - tr_t) * imm_px(7.0f);
                    const ImVec2 p0(pill_x0,
                                    anchor_bottom_y + trans_gap + slide);
                    const ImVec2 p1(p0.x + pill_w, p0.y + pill_h);
                    const float rounding = std::min(imm_px(18.0f), pill_h * 0.5f);
                    const float ga = clampf(anchor_a, 0.0f, 1.0f) * tr_t;

                    draw_glass_surface(dl, p0, p1, rounding, ga, 0.050f, 0.11f,
                                       0.16f);

                    float ty = p0.y + (pill_h - inner_h) * 0.5f;
                    if (!roman_lay.rows.empty())
                    {
                        const ImU32 rom_col =
                            lerp_col(ui_text_dim_u32(), ui_accent_text_u32(), 0.24f);
                        for (const TextRow &row : roman_lay.rows)
                        {
                            const float rw =
                                measure(g_ui_fonts.body, roman_lay.size, row.text);
                            float rx = pill_cx - rw * 0.5f;
                            if (anchor_align < 0)
                                rx = p0.x + pad_x;
                            else if (anchor_align > 0)
                                rx = p1.x - pad_x - rw;
                            dl->AddText(g_ui_fonts.body, roman_lay.size,
                                        ImVec2(rx, ty),
                                        ui_with_alpha(rom_col, 0.84f * ga),
                                        row.text.c_str());
                            ty += roman_lay.line_h;
                        }
                        ty += both_gap;
                    }
                    if (!trans_lay.rows.empty())
                    {
                        const ImU32 text_col =
                            lerp_col(ui_text_u32(), ui_accent_text_u32(), 0.10f);
                        for (const TextRow &row : trans_lay.rows)
                        {
                            const float rw = measure(g_ui_fonts.medium,
                                                     trans_lay.size, row.text);
                            float rx = pill_cx - rw * 0.5f;
                            if (anchor_align < 0)
                                rx = p0.x + pad_x;
                            else if (anchor_align > 0)
                                rx = p1.x - pad_x - rw;
                            dl->AddText(g_ui_fonts.medium, trans_lay.size,
                                        ImVec2(rx, ty),
                                        ui_with_alpha(text_col, 0.94f * ga),
                                        row.text.c_str());
                            ty += trans_lay.line_h;
                        }
                    }
                }
            }
        }

        // Narrow layouts put the lyrics across the whole window, so the cover
        // column (and its title/artist) is not there. Keep a quiet caption at
        // the bottom that hands over to the chrome when it appears.
        if (!split && !draw_cover && !show_message && !display.id.empty())
        {
            const float cap_a = (1.0f - chrome_a) * view_a * 0.88f *
                                (transitioning ? switch_p : 1.0f);
            if (cap_a > 0.003f)
            {
                const float title_s = std::max(15.0f, std::min(20.0f, h * 0.021f));
                const float artist_s = std::max(12.0f, title_s * 0.72f);
                const std::string title = ui_ellipsize(
                    g_ui_fonts.semibold, title_s,
                    display.title.empty() ? "Nothing playing" : display.title,
                    w - pad * 2.0f);
                const std::string artist = ui_ellipsize(
                    g_ui_fonts.body, artist_s, display.artist, w - pad * 2.0f);
                const float ty = h - pad - l.bottom_safe - imm_px(40.0f);
                const float tw = measure(g_ui_fonts.semibold, title_s, title);
                dl->AddText(g_ui_fonts.semibold, title_s,
                            ImVec2((w - tw) * 0.5f, ty),
                            ui_with_alpha(ui_text_u32(), 0.82f * cap_a), title.c_str());
                if (!artist.empty())
                {
                    const float aw = measure(g_ui_fonts.body, artist_s, artist);
                    dl->AddText(g_ui_fonts.body, artist_s,
                                ImVec2((w - aw) * 0.5f, ty + title_s * 1.32f),
                                ui_with_alpha(ui_text_dim_u32(), 0.72f * cap_a),
                                artist.c_str());
                }
            }
        }

        // ---- Auto-hiding chrome ----
        if (chrome_a > 0.003f)
        {
            const float ca = chrome_a * view_a;
            const float top_h = std::max(imm_px(88.0f), h * 0.14f);
            dl->AddRectFilledMultiColor(
                wp, ImVec2(wp.x + w, wp.y + top_h),
                ui_with_alpha(ui_col(ui_c().bg), 0.48f * ca),
                ui_with_alpha(ui_col(ui_c().bg), 0.48f * ca),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f));

            // Top-left status pill (+ title/artist on narrow layouts where the
            // left artwork column is hidden).
            const float meta_y = wp.y + pad * 0.62f;
            const float text_x = wp.x + pad;
            const bool any_word_sync =
                lx && lx->synced &&
                std::any_of(lx->rich.begin(), lx->rich.end(),
                            [](const RichLyricLine &r) { return !r.words.empty(); });
            bool status_duet = false;
            if (lx && !lx->rich.empty())
            {
                std::string fag;
                for (const auto &rl : lx->rich)
                {
                    if (rl.agent.empty()) continue;
                    if (fag.empty()) fag = rl.agent;
                    else if (rl.agent != fag) { status_duet = true; break; }
                }
            }
            // Quiet, borderless studio status line (no redundant "NOW PLAYING"
            // capsule badge, no glowing/pulsing dot, sentence/title case).
            std::string mode_tag;
            if (lx && lx->ok && !lx->none && !lx->lines.empty())
            {
                mode_tag = any_word_sync ? "Word sync"
                                         : (lx->synced ? "Synced" : "Plain lyrics");
                if (!lx->source.empty())
                    mode_tag += " \xc2\xb7 " + lx->source;
                if (status_duet)
                    mode_tag += " \xc2\xb7 Duet";
            }
            const float pill_h = imm_px(30.0f);
            const float status_fs = 13.2f;
            const float dot_r = imm_px(3.0f);
            float status_w = 0.0f;
            const float mid_y = meta_y + pill_h * 0.5f;
            float sx = text_x;
            if (state.playing && !mode_tag.empty())
            {
                // Static playback indicator dot (real state: playing vs paused)
                dl->AddCircleFilled(ImVec2(sx + dot_r, mid_y), dot_r,
                                    ui_with_alpha(ui_accent_text_u32(), 0.92f * ca), 14);
                sx += dot_r * 2.0f + imm_px(8.0f);
                status_w += dot_r * 2.0f + imm_px(8.0f);
            }
            if (!mode_tag.empty())
            {
                const float tw = measure(g_ui_fonts.medium, status_fs, mode_tag);
                dl->AddText(g_ui_fonts.medium, status_fs,
                            ImVec2(sx, mid_y - status_fs * 0.52f),
                            ui_with_alpha(ui_text_dim_u32(), 0.92f * ca), mode_tag.c_str());
                status_w += tw;
            }
            const ImVec2 sp1(text_x + status_w, meta_y + pill_h);

            if (!split || draw_cover || zen > 0.5f)
            {
                const float zen_cap_a = (!split || draw_cover) ? ca : ca * zen;
                const float title_base = 17.5f;
                const float artist_base = 13.0f;
                const float max_title_w = std::max(80.0f, w * 0.42f);
                const std::string title = ui_ellipsize(
                    g_ui_fonts.semibold, title_base,
                    display.title.empty() ? "Nothing playing" : display.title,
                    max_title_w);
                const std::string artist =
                    ui_ellipsize(g_ui_fonts.body, artist_base, display.artist, max_title_w);
                const float ty0 = sp1.y + imm_px(10.0f);
                dl->AddText(g_ui_fonts.semibold, title_base,
                            ImVec2(text_x, ty0),
                            ui_with_alpha(ui_text_u32(), 0.96f * zen_cap_a), title.c_str());
                if (!artist.empty())
                    dl->AddText(g_ui_fonts.body, artist_base,
                                ImVec2(text_x, ty0 + title_base * 1.32f),
                                ui_with_alpha(ui_text_dim_u32(), 0.85f * zen_cap_a),
                                artist.c_str());
            }

            // Unified Top-Right Quick-Controls Toolbar (single radius_md glass
            // container, respecting the 2-glass-surface dose cap with the dock).
            {
                const float tb_h = imm_px(32.0f);
                const float tb_y = meta_y;
                const float tb_s = 12.8f;
                const float tb_r = imm_px(11.0f);
                const float seg_r = imm_px(7.0f);
                const float pad_in = imm_px(4.0f);
                const float sep_gap = imm_px(7.0f);
                const bool have_lx = (lx && lx->ok && !lx->none && !lx->lines.empty());
                const bool show_zen = have_lx && split && !no_lyrics_only;
                const bool show_align = have_lx && !status_duet;
                const bool show_off = have_lx && lx->synced;

                const std::string zen_lbl = state.settings.lyrics_immersive_zen ? "Focus On" : "Focus";
                const int align_mode =
                    std::clamp(state.settings.lyrics_immersive_align, 0, 2);
                const std::string align_lbl =
                    align_mode == 1 ? "Left" : (align_mode == 2 ? "Right" : "Center");
                char obuf[24];
                std::snprintf(obuf, sizeof(obuf), "%+.1fs", state.settings.lyrics_offset);
                const std::string ostr = (std::fabs(state.settings.lyrics_offset) < 0.04f)
                                             ? "0.0s"
                                             : std::string(obuf);
                const bool shifted = std::fabs(state.settings.lyrics_offset) >= 0.04f;

                const float close_w = imm_px(30.0f);
                const float zen_w = show_zen ? (measure(g_ui_fonts.medium, tb_s, zen_lbl) + imm_px(18.0f)) : 0.0f;
                const float tr_w = have_lx ? (measure(g_ui_fonts.medium, tb_s, "Tr") + imm_px(18.0f)) : 0.0f;
                const float ref_w = have_lx ? imm_px(28.0f) : 0.0f;
                const float align_w = show_align ? (measure(g_ui_fonts.medium, tb_s, align_lbl) + imm_px(18.0f)) : 0.0f;
                const float scale_btn_w = imm_px(26.0f);
                const float scale_grp_w = have_lx ? (scale_btn_w * 2.0f) : 0.0f;
                const float off_btn_w = imm_px(20.0f);
                const float off_mid_w = measure(g_ui_fonts.medium, tb_s * 0.95f, ostr) + imm_px(12.0f);
                const float off_grp_w = show_off ? (off_btn_w * 2.0f + off_mid_w) : 0.0f;

                const float max_tb_w = std::max(close_w + pad_in * 2.0f,
                                                (wp.x + w - pad) - (sp1.x + imm_px(20.0f)));
                bool fit_off = show_off;
                bool fit_scale = have_lx;
                bool fit_align = show_align;
                bool fit_ref = have_lx;
                bool fit_tr = have_lx;
                bool fit_zen = show_zen;
                auto calc_tb_w = [&]() -> float {
                    float total = pad_in * 2.0f + close_w;
                    auto add = [&](bool on, float gw) {
                        if (on && gw > 0.0f)
                            total += sep_gap + gw;
                    };
                    add(fit_zen, zen_w);
                    add(fit_tr, tr_w);
                    add(fit_ref, ref_w);
                    add(fit_align, align_w);
                    add(fit_scale, scale_grp_w);
                    add(fit_off, off_grp_w);
                    return total;
                };
                if (calc_tb_w() > max_tb_w) fit_off = false;
                if (calc_tb_w() > max_tb_w) fit_scale = false;
                if (calc_tb_w() > max_tb_w) fit_align = false;
                if (calc_tb_w() > max_tb_w) fit_ref = false;
                if (calc_tb_w() > max_tb_w) fit_tr = false;
                if (calc_tb_w() > max_tb_w) fit_zen = false;

                const float tb_total_w = calc_tb_w();
                const ImVec2 tb0(wp.x + w - pad - tb_total_w, tb_y);
                const ImVec2 tb1(wp.x + w - pad, tb_y + tb_h);
                draw_app_bar_surface(dl, tb0, tb1, tb_r, ca);

                float xcur = tb0.x + pad_in;
                const float by0 = tb_y + imm_px(3.0f);
                const float bh = tb_h - imm_px(6.0f);
                bool need_sep = false;
                auto draw_sep = [&]() {
                    if (!need_sep)
                    {
                        need_sep = true;
                        return;
                    }
                    const float sx_sep = xcur + sep_gap * 0.5f;
                    dl->AddLine(ImVec2(sx_sep, tb_y + imm_px(8.0f)),
                                ImVec2(sx_sep, tb_y + tb_h - imm_px(8.0f)),
                                ui_with_alpha(ui_overlay_u32(1.0f), 0.14f * ca), imm_px(1.0f));
                    xcur += sep_gap;
                };
                auto tb_item = [&](const char *id, const std::string &lbl, float iw,
                                   bool active_on, const char *tip,
                                   bool use_ico = false, UiIcon ico = UiIcon::Close) -> bool {
                    const ImVec2 p0(xcur, by0);
                    const ImVec2 p1(xcur + iw, by0 + bh);
                    bool hov = false, clk = false;
                    if (ca > 0.15f)
                    {
                        ImGui::SetCursorScreenPos(p0);
                        ImGui::InvisibleButton(id, ImVec2(iw, bh));
                        const ui_kbd::ItemResult kb = ui_kbd::item(seg_r);
                        hov = ImGui::IsItemHovered() || kb.focused;
                        clk = ImGui::IsItemClicked() || kb.activated;
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            if (tip)
                                ImGui::SetTooltip("%s", tip);
                        }
                    }
                    if (active_on)
                        dl->AddRectFilled(p0, p1, ui_accent_u32(0.22f * ca), seg_r);
                    else if (hov)
                        dl->AddRectFilled(p0, p1, ui_with_alpha(ui_overlay_u32(0.11f), ca), seg_r);
                    const ImU32 tc = active_on ? ui_accent_text_u32()
                                               : (hov ? ui_text_u32()
                                                      : ui_with_alpha(ui_text_u32(), 0.80f));
                    if (use_ico)
                    {
                        ui_draw_icon(dl, ico, ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f),
                                     bh * 0.50f, ui_with_alpha(tc, 0.95f * ca), 1.55f);
                    }
                    else
                    {
                        const float lw = measure(g_ui_fonts.medium, tb_s, lbl);
                        dl->AddText(g_ui_fonts.medium, tb_s,
                                    ImVec2(p0.x + (iw - lw) * 0.5f,
                                           p0.y + (bh - tb_s) * 0.5f - imm_px(0.5f)),
                                    ui_with_alpha(tc, 0.95f * ca), lbl.c_str());
                    }
                    xcur += iw;
                    return clk;
                };

                if (fit_off)
                {
                    draw_sep();
                    if (tb_item("##imm_off_dec", "-", off_btn_w, false, "Lyrics earlier -0.1s ([)"))
                    {
                        state.settings.lyrics_offset =
                            clampf(std::round((state.settings.lyrics_offset - 0.1f) * 10.0f) / 10.0f, -5.0f, 5.0f);
                        save_settings(state.settings);
                        animating = true;
                    }
                    if (tb_item("##imm_off_rst", ostr, off_mid_w, shifted, "Lyrics timing offset (click to reset)"))
                    {
                        state.settings.lyrics_offset = 0.0f;
                        save_settings(state.settings);
                        animating = true;
                    }
                    if (tb_item("##imm_off_inc", "+", off_btn_w, false, "Lyrics later +0.1s (])"))
                    {
                        state.settings.lyrics_offset =
                            clampf(std::round((state.settings.lyrics_offset + 0.1f) * 10.0f) / 10.0f, -5.0f, 5.0f);
                        save_settings(state.settings);
                        animating = true;
                    }
                }
                if (fit_scale)
                {
                    draw_sep();
                    char dec_tip[48], inc_tip[48];
                    const int pct = (int)std::lround(state.settings.lyrics_immersive_scale * 100.0f);
                    std::snprintf(dec_tip, sizeof(dec_tip), "Smaller lyrics (%d%%)", pct);
                    std::snprintf(inc_tip, sizeof(inc_tip), "Larger lyrics (%d%%)", pct);
                    if (tb_item("##imm_font_dec", "A-", scale_btn_w, false, dec_tip))
                    {
                        state.settings.lyrics_immersive_scale =
                            clampf(std::round((state.settings.lyrics_immersive_scale - 0.08f) * 100.0f) / 100.0f,
                                   0.75f, 1.35f);
                        save_settings(state.settings);
                        animating = true;
                    }
                    if (tb_item("##imm_font_inc", "A+", scale_btn_w, false, inc_tip))
                    {
                        state.settings.lyrics_immersive_scale =
                            clampf(std::round((state.settings.lyrics_immersive_scale + 0.08f) * 100.0f) / 100.0f,
                                   0.75f, 1.35f);
                        save_settings(state.settings);
                        animating = true;
                    }
                }
                if (fit_align)
                {
                    draw_sep();
                    if (tb_item("##imm_tb_align", align_lbl, align_w, false,
                                "Switch solo alignment: Centered / Left / Right"))
                    {
                        state.settings.lyrics_immersive_align = (align_mode + 1) % 3;
                        save_settings(state.settings);
                        animating = true;
                    }
                }
                if (fit_ref)
                {
                    draw_sep();
                    if (tb_item("##imm_tb_refresh", "", ref_w, false,
                                "Refetch lyrics from providers", true, UiIcon::Refresh))
                    {
                        state.lyrics_refresh_requested = true;
                        animating = true;
                    }
                }
                if (fit_tr)
                {
                    draw_sep();
                    if (tb_item("##imm_tb_tr", "Tr", tr_w,
                                state.settings.lyrics_immersive_translations,
                                "Toggle translations / romanization (T)"))
                    {
                        state.settings.lyrics_immersive_translations =
                            !state.settings.lyrics_immersive_translations;
                        save_settings(state.settings);
                        animating = true;
                    }
                }
                if (fit_zen)
                {
                    draw_sep();
                    if (tb_item("##imm_tb_zen", zen_lbl, zen_w,
                                state.settings.lyrics_immersive_zen,
                                "Toggle Focus / Cinema mode (Z)"))
                    {
                        state.settings.lyrics_immersive_zen = !state.settings.lyrics_immersive_zen;
                        save_settings(state.settings);
                        animating = true;
                    }
                }
                draw_sep();
                if (tb_item("##imm_close", "", close_w, false,
                            "Exit fullscreen (Esc)", true, UiIcon::Close))
                {
                    state.lyrics_immersive = false;
                    state.repaint_requested = true;
                }
            }

            // ---- Floating Liquid-Glass Control Dock ----
            draw_immersive_playback_dock(state, player, ca, motion, lx);
        }

        // ---- Inline Copy-Lyric confirmation toast ----
        if (now < g_imm.copy_toast_until && !g_imm.copy_toast_text.empty())
        {
            const float rem = (float)(g_imm.copy_toast_until - now);
            const float ta = clampf(rem / 0.35f, 0.0f, 1.0f) * view_a;
            const float ts = imm_px(12.5f);
            const float tw = measure(g_ui_fonts.medium, ts, g_imm.copy_toast_text);
            const float pw = tw + imm_px(28.0f);
            const float ph = imm_px(30.0f);
            const ImVec2 tp0(focal.x - pw * 0.5f,
                             wp.y + h - pad - l.bottom_safe - imm_px(142.0f));
            const ImVec2 tp1(tp0.x + pw, tp0.y + ph);
            draw_glass_surface(dl, tp0, tp1, ph * 0.5f, ta, 0.10f, 0.28f, 0.35f);
            dl->AddText(g_ui_fonts.medium, ts,
                        ImVec2(focal.x - tw * 0.5f, tp0.y + (ph - ts) * 0.5f - imm_px(0.5f)),
                        ui_with_alpha(ui_accent_text_u32(), 0.96f * ta),
                        g_imm.copy_toast_text.c_str());
            animating = true;
        }

        // ---- One-time Esc hint ----
        const float hint_age = (float)(now - g_hint_start);
        if (hint_age < 5.5f)
        {
            float a = 1.0f;
            if (hint_age < 0.35f)
                a = hint_age / 0.35f;
            else if (hint_age > 4.6f)
                a = clampf((5.5f - hint_age) / 0.9f, 0.0f, 1.0f);
            const float y = h - pad - imm_px(120.0f) - l.bottom_safe;
            const std::string hint =
                "Esc to exit  \xC2\xB7  Click line to jump  \xC2\xB7  Right-click or C to copy  \xC2\xB7  Z focus mode";
            const float hs = 12.0f;
            const float tw = measure(g_ui_fonts.medium, hs, hint);
            const float hx = (w - tw) * 0.5f;
            const float ha = a * chrome_a;
            if (ha > 0.02f)
            {
                const bool light_h = ui_theme_is_light();
                dl->AddRectFilled(ImVec2(hx - imm_px(12.0f), y - imm_px(4.0f)),
                                  ImVec2(hx + tw + imm_px(12.0f), y + hs + imm_px(5.0f)),
                                  light_h ? IM_COL32(255, 255, 255, (int)(165.0f * ha))
                                          : IM_COL32(8, 8, 12, (int)(140.0f * ha)),
                                  imm_px(8.0f));
                dl->AddText(g_ui_fonts.medium, hs,
                            ImVec2(hx, y),
                            ui_with_alpha(ui_text_dim_u32(), 0.94f * ha), hint.c_str());
            }
            animating = true;
        }

        // ---- Close / exit ----
        if (g_imm.exiting && g_imm.exit >= 1.0f)
        {
            ImGui::CloseCurrentPopup();
            s_open = false;
            state.lyrics_immersive = false;
            ui_audio_stop();
            g_imm.exiting = false;
        }

        if (animating)
        {
            ui_anim_request();
            set_lyrics_animating(true);
        }
        else
        {
            set_lyrics_animating(false);
        }

        // Right-clicking the artwork opens the same track menu as the rows.
        ui_track_context_menu(state, display, false, false, nullptr, nullptr, nullptr);

        ImGui::EndPopup();
    }
    else
    {
        s_open = false;
        state.lyrics_immersive = false;
        ui_audio_stop();
    }

    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(5);
}
