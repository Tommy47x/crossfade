#include "ui.h"
#include "ui_audio_reactive.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_layout.h"
#include "ui_theme.h"
#include "mpvplayer.h"
#include "texture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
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
    return clampf(size * 1.55f, ui_px(52.0f), ui_px(92.0f));
}

bool blank(const std::string &s)
{
    for (char c : s)
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            return false;
    return true;
}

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
};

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
    const unsigned int base = dl->VtxBuffer.Size;
    dl->PrimReserve(idx_count, vtx_count);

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

// Smooth glowing ring. Unlike AddCircle, the colour is a vertex-interpolated
// bell across the whole band (zero at both edges, brightest in the middle), so
// a wavefront reads as a soft halo like the ambient background blooms instead
// of a hard pen stroke.
void soft_ring(ImDrawList *dl, ImVec2 centre, float radius, float width,
               ImVec4 col, float peak, int segs = 144)
{
    if (radius <= 0.5f || width <= 0.25f || peak <= 0.0005f)
        return;
    constexpr int kRows = 8;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vtx_count = (kRows + 1) * segs;
    const int idx_count = kRows * segs * 6;
    const unsigned int base = dl->VtxBuffer.Size;
    dl->PrimReserve(idx_count, vtx_count);

    const float inner = radius - width * 0.5f;
    for (int r = 0; r <= kRows; ++r)
    {
        const float t = (float)r / (float)kRows;
        const float rr = inner + width * t;
        const float edge = 1.0f - std::fabs(2.0f * t - 1.0f);
        const float a = peak * edge * edge;
        const ImU32 c = ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, a));
        for (int s = 0; s < segs; ++s)
        {
            const float ang = (float)s / (float)segs * 6.28318530718f;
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

ImVec4 mix4(const ImVec4 &a, const ImVec4 &b, float t)
{
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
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

int count_cp(const std::string &s)
{
    int n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80)
            ++n;
    return n;
}

int count_cp_layout(const TextLayout &lay)
{
    int n = 0;
    for (const TextRow &r : lay.rows)
        n += count_cp(r.text);
    return n;
}

ImU32 lerp_col(ImU32 a, ImU32 b, float t)
{
    t = clampf(t, 0.0f, 1.0f);
    const ImVec4 ca = ImGui::ColorConvertU32ToFloat4(a);
    const ImVec4 cb = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::GetColorU32(ImVec4(ca.x + (cb.x - ca.x) * t,
                                     ca.y + (cb.y - ca.y) * t,
                                     ca.z + (cb.z - ca.z) * t,
                                     ca.w + (cb.w - ca.w) * t));
}

// One karaoke row, drawn glyph by glyph. `reveal` is measured in glyphs, so
// the colour front can sit between two letters. The letter at the front also
// grows a little and settles back as the front moves on, which marks the note
// being sung without changing the line's size or position.
void draw_sweep_glyphs(ImDrawList *dl, ImFont *font, float size, float x, float y,
                       const std::string &text, ImU32 unsung, ImU32 lit,
                       float reveal, float glow)
{
    const ImU32 glow_col = ui_accent_text_u32();
    const char *p = text.c_str();
    const char *end = p + text.size();
    int gi = 0;
    float gx = x;
    while (p < end)
    {
        const char *q = next_cp(p, end);
        const std::string glyph(p, (std::size_t)(q - p));
        const float w = measure(font, size, glyph);
        const bool space = glyph[0] == ' ' || glyph[0] == '\t';
        if (!space)
        {
            const float frac = clampf(reveal - (float)gi, 0.0f, 1.0f);
            // Soft leading wave: a very low-amplitude envelope that reaches a
            // little ahead of the sweep and settles behind it. Deliberately
            // subtle — it should read as light and air in the type, not as
            // letters bouncing.
            const float dist = reveal - ((float)gi + 0.5f);
            const float sigma = dist >= 0.0f ? 0.85f : 1.25f;
            const float wave =
                std::exp(-0.5f * (dist * dist) / (sigma * sigma));
            const float gs = size * (1.0f + 0.06f * wave);
            const float gw = measure(font, gs, glyph);
            const float dx = (w - gw) * 0.5f;
            const float dy = (size - gs) * 0.5f - 0.012f * size * wave;
            if (glow > 0.001f && wave > 0.02f)
            {
                const float o = (1.4f + 1.2f * glow) *
                                (gs / std::max(1.0f, size));
                const float a = glow * 0.050f * wave;
                dl->AddText(font, gs, ImVec2(gx + dx - o, y + dy),
                            ui_with_alpha(glow_col, a), glyph.c_str());
                dl->AddText(font, gs, ImVec2(gx + dx + o, y + dy),
                            ui_with_alpha(glow_col, a), glyph.c_str());
                dl->AddText(font, gs, ImVec2(gx + dx, y + dy - o),
                            ui_with_alpha(glow_col, a), glyph.c_str());
                dl->AddText(font, gs, ImVec2(gx + dx, y + dy + o),
                            ui_with_alpha(glow_col, a), glyph.c_str());
            }
            dl->AddText(font, gs, ImVec2(gx + dx, y + dy),
                        lerp_col(unsung, lit, frac), glyph.c_str());
        }
        gx += w;
        p = q;
        ++gi;
    }
}

void draw_rows(ImDrawList *dl, ImFont *font, const TextLayout &lay, ImVec2 center,
               ImU32 col, float alpha, float scale, float glow,
               float karaoke = -1.0f, float unsung_tint = 0.0f)
{
    if (alpha <= 0.001f)
        return;
    const float size = lay.size * scale;
    const float line_h = lay.line_h * scale;
    const float total_h = (float)lay.rows.size() * line_h;
    float y = center.y - total_h * 0.5f;
    const ImU32 glow_col = ui_accent_text_u32();
    // Un-sung text stays readable but recedes; the accent "fills" it in as the
    // line plays, like a karaoke wipe.
    const ImU32 unsung_base =
        unsung_tint > 0.0f
            ? lerp_col(ui_text_dim_u32(), ui_accent_text_u32(),
                       0.42f * unsung_tint)
            : ui_text_dim_u32();
    const ImU32 unsung = ui_with_alpha(unsung_base, alpha * 0.80f);
    const int total = karaoke >= 0.0f ? std::max(1, count_cp_layout(lay)) : 0;
    const float reveal = clampf(karaoke, 0.0f, 1.0f) * (float)total;
    int seen = 0;

    for (const TextRow &row : lay.rows)
    {
        const float w = measure(font, size, row.text);
        const float x = center.x - w * 0.5f;
        if (karaoke >= 0.0f && !row.text.empty())
        {
            draw_sweep_glyphs(dl, font, size, x, y, row.text, unsung,
                              ui_with_alpha(col, alpha), reveal - (float)seen,
                              glow);
            seen += count_cp(row.text);
        }
        else
        {
            if (glow > 0.01f && !row.text.empty())
            {
                const float o = (1.4f + 1.8f * glow) * scale;
                const float a = alpha * 0.075f * glow;
                dl->AddText(font, size, ImVec2(x - o, y), ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x + o, y), ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x, y - o), ui_with_alpha(glow_col, a), row.text.c_str());
                dl->AddText(font, size, ImVec2(x, y + o), ui_with_alpha(glow_col, a), row.text.c_str());
            }
            if (!row.text.empty())
                dl->AddText(font, size, ImVec2(x, y), ui_with_alpha(col, alpha), row.text.c_str());
        }
        y += line_h;
    }
}

// Active-line word renderer in the app's own style: the words light up one by
// one, with no bounce, particles or theme swap. The only extra is a very
// subtle glow around the letter currently being sung.
bool draw_words_app(ImDrawList *dl, ImFont *font, float size, ImVec2 center,
                    float max_w, const RichLyricLine &line, double t,
                    double line_start_at, double line_end_at, float alpha,
                    float glow_tail = 0.0f, float line_h = 0.0f)
{
    struct W
    {
        std::string text;
        double start;
        double end;
    };
    std::vector<W> words;
    if (!line.words.empty())
        for (const LyricWord &w : line.words)
            words.push_back({w.text, w.start_ms / 1000.0, w.end_ms / 1000.0});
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

    const float space_w = measure(font, size, " ");
    std::vector<float> advance;
    float total_w = 0.0f;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        const float ww = measure(font, size, words[i].text);
        const bool has_space = !words[i].text.empty() &&
                               (words[i].text.back() == ' ' || words[i].text.back() == '\t');
        const bool needs_gap = !has_space && i + 1 < words.size() &&
                               line.text.find(' ') != std::string::npos;
        advance.push_back(ww + (needs_gap ? space_w : 0.0f));
        total_w += advance.back();
    }
    if (total_w > max_w)
        return false;

    float x = center.x - total_w * 0.5f;
    // Match draw_rows(): text is centred on the line box, not on the glyph
    // size. Using size*0.5 here made the line jump a few pixels when the
    // renderer hands over from the word sweep to the plain row.
    const float y = center.y - (line_h > 0.0f ? line_h : size) * 0.5f;
    const ImU32 accent = ui_accent_text_u32();
    const ImU32 dim = ui_text_dim_u32();
    for (std::size_t wi = 0; wi < words.size(); ++wi)
    {
        const W &w = words[wi];
        const bool past = t >= w.end;
        const bool current = t >= w.start && t < w.end;
        if (past)
        {
            dl->AddText(font, size, ImVec2(x, y), ui_with_alpha(accent, alpha),
                        w.text.c_str());
            // Let the final word keep the active-syllable glow while the verse
            // rises: glow_tail comes from the line's on-screen distance, so the
            // effect fades with the upward motion instead of a timer.
            if (wi + 1 == words.size() && glow_tail > 0.001f)
            {
                std::string trimmed = w.text;
                while (!trimmed.empty() &&
                       (trimmed.back() == ' ' || trimmed.back() == '\t'))
                    trimmed.pop_back();
                if (!trimmed.empty())
                {
                    const char *begin = trimmed.c_str();
                    const char *endp = begin + trimmed.size();
                    const char *last = begin;
                    const char *it = begin;
                    while (it < endp)
                    {
                        last = it;
                        it = next_cp(it, endp);
                    }
                    const std::string glyph(last, (std::size_t)(endp - last));
                    const float prefix = measure(
                        font, size, std::string(begin, (std::size_t)(last - begin)));
                    // Continue the syllable effect: the letter grows and glows
                    // briefly as the verse starts to rise, then both decay with
                    // glow_tail while it travels upward.
                    const float boost =
                        clampf((float)((t - w.end) / 0.12), 0.0f, 1.0f) * glow_tail;
                    const float gs = size * (1.0f + 0.06f * boost);
                    const float gw0 = measure(font, size, glyph);
                    const float gw = measure(font, gs, glyph);
                    const float dx = (gw0 - gw) * 0.5f;
                    const float dy = (size - gs) * 0.5f;
                    const float o = 1.5f;
                    const float a = alpha * 0.10f * glow_tail;
                    dl->AddText(font, gs, ImVec2(x + prefix + dx - o, y + dy),
                                ui_with_alpha(accent, a), glyph.c_str());
                    dl->AddText(font, gs, ImVec2(x + prefix + dx + o, y + dy),
                                ui_with_alpha(accent, a), glyph.c_str());
                    dl->AddText(font, gs, ImVec2(x + prefix + dx, y + dy - o),
                                ui_with_alpha(accent, a), glyph.c_str());
                    dl->AddText(font, gs, ImVec2(x + prefix + dx, y + dy + o),
                                ui_with_alpha(accent, a), glyph.c_str());
                    if (boost > 0.001f)
                        dl->AddText(font, gs, ImVec2(x + prefix + dx, y + dy),
                                    ui_with_alpha(accent, alpha * boost), glyph.c_str());
                }
            }
        }
        else if (!current)
        {
            dl->AddText(font, size, ImVec2(x, y), ui_with_alpha(dim, alpha),
                        w.text.c_str());
        }
        else
        {
            // The word is a karaoke sweep, not a snap: keep the unsung text
            // dim and brighten it one glyph at a time from left to right.
            // The glyph at the leading edge grows slightly as it is sung.
            std::string glyphs = w.text;
            while (!glyphs.empty() && (glyphs.back() == ' ' || glyphs.back() == '\t'))
                glyphs.pop_back();
            const double span = std::max(0.05, w.end - w.start);
            const float p = clampf((float)((t - w.start) / span), 0.0f, 1.0f);
            if (glyphs.empty())
            {
                dl->AddText(font, size, ImVec2(x, y), ui_with_alpha(dim, alpha),
                            w.text.c_str());
            }
            else
            {
                const int glyph_count = std::max(1, count_cp(glyphs));
                draw_sweep_glyphs(dl, font, size, x, y, glyphs,
                                  ui_with_alpha(dim, alpha),
                                  ui_with_alpha(accent, alpha),
                                  p * (float)glyph_count, alpha);
            }
        }

        x += advance[wi];
    }
    return true;
}

// Artwork-only state: while lyrics are loading (or when a track has none),
// show the cover, title and artist instead of an empty message. The blurred
// cover already lives in the backdrop; this is the sharp card on top.
void draw_cover_card(ImDrawList *dl, const Track &display, ImVec2 focal,
                     float w, float h, float alpha, float y_shift = 0.0f)
{
    if (alpha <= 0.003f)
        return;
    const float s = std::min(w, h);
    const ImVec2 fc(focal.x, focal.y + y_shift);
    const float art = std::min(s * 0.48f, std::min(w * 0.44f, 520.0f));
    const ImVec2 p0(fc.x - art * 0.5f, fc.y - art * 0.62f);
    const ImVec2 p1(p0.x + art, p0.y + art);
    const float rounding = std::max(8.0f, art * 0.035f);
    dl->AddRectFilled(ImVec2(p0.x + 8.0f, p0.y + 14.0f), ImVec2(p1.x + 8.0f, p1.y + 14.0f),
                      ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.30f * alpha), rounding);
    TextureInfo ti = texture_cover_info(display.thumbnail_url, display.id);
    if (ti.id != 0)
    {
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (cover_uv(ti, art, art, u0, v0, u1, v1))
            dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, p0, p1, ImVec2(u0, v0),
                                ImVec2(u1, v1), ui_with_alpha(IM_COL32_WHITE, alpha),
                                rounding);
    }
    else
    {
        dl->AddRectFilled(p0, p1, ui_with_alpha(ui_accent_u32(0.22f), alpha), rounding);
        dl->AddRect(p0, p1, ui_with_alpha(ui_accent_u32(0.35f), alpha), rounding, 0, 1.0f);
    }
    float ty = p1.y + std::max(18.0f, art * 0.06f);
    const float title_size = std::max(22.0f, std::min(38.0f, art * 0.09f));
    const std::string title = ui_ellipsize(g_ui_fonts.semibold, title_size,
                                           display.title.empty() ? "Nothing playing" : display.title,
                                           w * 0.78f);
    const float tw = measure(g_ui_fonts.semibold, title_size, title);
    dl->AddText(g_ui_fonts.semibold, title_size,
                ImVec2(fc.x - tw * 0.5f, ty),
                ui_with_alpha(ui_text_u32(), 0.94f * alpha), title.c_str());
    ty += title_size * 1.35f;
    if (!display.artist.empty())
    {
        const float as = std::max(14.0f, title_size * 0.52f);
        const std::string ar = ui_ellipsize(g_ui_fonts.body, as, display.artist, w * 0.72f);
        const float aw = measure(g_ui_fonts.body, as, ar);
        dl->AddText(g_ui_fonts.body, as, ImVec2(fc.x - aw * 0.5f, ty),
                    ui_with_alpha(ui_text_dim_u32(), 0.80f * alpha), ar.c_str());
    }
}

// The artwork column kept from the immersive experiment: wide windows put the
// sharp cover on the left and the existing line-timed lyrics on the right.
void draw_cover_column(ImDrawList *dl, const Track &display, ImVec2 centre,
                       float col_w, float h, float alpha, float y_shift = 0.0f)
{
    if (alpha <= 0.003f)
        return;
    const ImVec2 cc(centre.x, centre.y + y_shift);
    const float art = std::min(std::min(col_w * 0.86f, h * 0.56f), 560.0f);
    const ImVec2 p0(cc.x - art * 0.5f, cc.y - art * 0.55f);
    const ImVec2 p1(p0.x + art, p0.y + art);
    const float rounding = std::max(8.0f, art * 0.035f);
    dl->AddRectFilled(ImVec2(p0.x + 10.0f, p0.y + 18.0f), ImVec2(p1.x + 10.0f, p1.y + 18.0f),
                      ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.34f * alpha), rounding);
    TextureInfo ti = texture_cover_info(display.thumbnail_url, display.id);
    if (ti.id != 0)
    {
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (cover_uv(ti, art, art, u0, v0, u1, v1))
            dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, p0, p1, ImVec2(u0, v0),
                                ImVec2(u1, v1), ui_with_alpha(IM_COL32_WHITE, alpha),
                                rounding);
    }
    else
    {
        dl->AddRectFilled(p0, p1, ui_with_alpha(ui_accent_u32(0.22f), alpha), rounding);
        dl->AddRect(p0, p1, ui_with_alpha(ui_accent_u32(0.35f), alpha), rounding, 0, 1.0f);
    }
    float ty = p1.y + std::max(20.0f, art * 0.065f);
    const float title_size = std::max(22.0f, std::min(36.0f, art * 0.085f));
    const std::string title = ui_ellipsize(g_ui_fonts.semibold, title_size,
                                           display.title.empty() ? "Nothing playing" : display.title,
                                           col_w * 0.92f);
    const float tw = measure(g_ui_fonts.semibold, title_size, title);
    dl->AddText(g_ui_fonts.semibold, title_size,
                ImVec2(cc.x - tw * 0.5f, ty),
                ui_with_alpha(ui_text_u32(), 0.94f * alpha), title.c_str());
    ty += title_size * 1.35f;
    if (!display.artist.empty())
    {
        const float as = std::max(14.0f, title_size * 0.52f);
        const std::string ar = ui_ellipsize(g_ui_fonts.body, as, display.artist, col_w * 0.88f);
        const float aw = measure(g_ui_fonts.body, as, ar);
        dl->AddText(g_ui_fonts.body, as, ImVec2(cc.x - aw * 0.5f, ty),
                    ui_with_alpha(ui_text_dim_u32(), 0.80f * alpha), ar.c_str());
    }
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
        if (!blank(lx.lines[i]))
            return i;
    return -1;
}

// Instrumental rows count as blank for the loading bar: empty strings and
// notation such as ♪ / ♫ / "...". Real words never do.
bool is_blank_lyric(const std::string &s)
{
    const std::string marks[] = {"♪", "♫", "♩", "♬", "…", "...", "--", "-",
                                 "*", "•", "·"};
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
    if (t1 <= t0)
        t1 = t0 + 0.5;
    return clampf((float)((t - t0) / (t1 - t0)), 0.0f, 1.0f);
}

std::vector<int> immersive_active_group(const Lyrics &lx, const AppState &state,
                                        const MpvPlayer &player)
{
    std::vector<int> group;
    if (!lx.synced || lx.lines.empty() || lx.times.empty())
        return group;
    const double t = lyrics_playback_time(state, player) -
                     state.settings.lyrics_offset;

    int last = -1;
    for (int i = 0; i < (int)lx.lines.size(); ++i)
        if (lyric_start_time(lx, i) <= t)
            last = i;
    if (last < 0)
        return group;

    // The component owns the whole overlap interval, including the tail after
    // the shorter singer finishes, so both rows stay lit until the next
    // distinct line begins.
    return lyric_component_for_index(lx, last);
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
    const double raw_pos = lyrics_playback_time(state, player);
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

void draw_energy_circle(ImDrawList *dl, const EnergyLoader &loader,
                        ImmersiveAnim &anim, const ImVec2 &wp, float left,
                        float right, float center_y, float size, float view_a,
                        bool motion, bool &animating)
{
    if (!dl || view_a <= 0.003f || left >= right ||
        (!loader.active && !loader.hit))
        return;

    const float diameter = energy_band_height(size);
    const float radius = diameter * 0.5f;
    const float text_h = size * 1.26f;
    // The ring always sits in the pocket above the focal lyric: above the
    // first word for the intro, above the upcoming line for a gap.
    const ImVec2 centre(wp.x + (left + right) * 0.5f,
                        wp.y + center_y - text_h * 0.5f - radius -
                            ui_px(14.0f));
    const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ui_accent_u32(1.0f));
    const float thickness = std::max(ui_px(2.5f), radius * 0.11f);
    constexpr float kTau = 6.2831853f;
    constexpr float kTop = -1.5707963f;
    // Linear, not eased: the arc position is the real time remaining until the
    // next lyric starts.
    const float p = clampf(loader.progress, 0.0f, 1.0f);

    if (loader.active)
    {
        const bool live = motion && loader.moving;
        const float dt = clampf(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);
        const float bass =
            clampf(loader.bass + 0.45f * loader.beat, 0.0f, 1.0f);

        // High-band onset: the "drop". A new ripple is only born when the
        // treble/instrument energy jumps, not while a note is merely held, so
        // silence genuinely hides the effect again. A short cooldown lets a
        // run of consecutive high notes lay down overlapping wave trains.
        const float high =
            clampf(std::max(loader.treble, loader.pluck) +
                       0.28f * loader.instrument + 0.15f * loader.density,
                   0.0f, 1.0f);
        if (!anim.circle_init)
        {
            anim.circle_init = true;
            anim.circle_high_prev = high;
            anim.circle_pulse =
                1.0f + 0.035f * bass + 0.030f * anim.circle_drop;
        }
        if (live)
        {
            anim.circle_high_cool =
                std::max(0.0f, anim.circle_high_cool - dt);
            const bool rising =
                high > 0.24f && high > anim.circle_high_prev + 0.06f;
            if (rising && anim.circle_high_cool <= 0.0f)
            {
                CircleRipple &rp =
                    anim.circle_ripples[anim.circle_ripple_next];
                anim.circle_ripple_next =
                    (anim.circle_ripple_next + 1) % kCircleRipples;
                rp.active = true;
                rp.age = 0.0f;
                rp.strength = clampf(0.55f + 0.65f * high, 0.55f, 1.0f);
                anim.circle_high_cool = 0.085f;
                anim.circle_drop = 1.0f;
            }
            anim.circle_drop =
                std::max(0.0f, anim.circle_drop - dt / 0.38f);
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
            1.0f + 0.035f * bass + 0.010f * loader.beat +
            0.030f * anim.circle_drop;
        anim.circle_pulse +=
            (pulse_target - anim.circle_pulse) *
            (live ? 1.0f - std::exp(-dt * 7.0f) : 0.0f);
        const float pulse = clampf(anim.circle_pulse, 1.0f, 1.08f);
        const float ring_r = radius * pulse;

        // Theme-tinted bloom: strongest at the instant of a drop.
        soft_glow(dl, centre, ring_r * (1.30f + 0.10f * bass),
                  accent,
                  (0.045f + 0.030f * bass + 0.090f * anim.circle_drop) *
                      view_a,
                  4, 48);
        dl->AddCircleFilled(
            centre, ring_r * 1.01f,
            ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z,
                                      0.014f * view_a)),
            96);

        // Water ripples. Each drop emits a group of three smooth concentric
        // wavefronts. They start at the circle's outer edge (so they are
        // hidden under it) and ease out to the farthest screen corner, fading
        // as they travel. Drawing happens before the ring, so the timer stays
        // crisp on top.
        const ImVec2 ds = ImGui::GetIO().DisplaySize;
        const float far_x = std::max(centre.x, ds.x - centre.x);
        const float far_y = std::max(centre.y, ds.y - centre.y);
        const float max_r = std::sqrt(far_x * far_x + far_y * far_y) +
                            ui_px(48.0f);
        const float start_r = ring_r * 0.98f;
        for (int i = 0; i < kCircleRipples; ++i)
        {
            const CircleRipple &rp = anim.circle_ripples[i];
            if (!rp.active)
                continue;
            const float t = clampf(rp.age / kCircleRippleLife, 0.0f, 1.0f);
            // Quick launch, gentle deceleration: a drop spreading outward.
            const float ease = 1.0f - std::pow(1.0f - t, 2.4f);
            const float r = start_r + (max_r - start_r) * ease;
            const float fade = (1.0f - t) * (1.0f - t);
            const float gap = ui_px(9.0f) + ui_px(18.0f) * rp.strength;
            for (int k = 0; k < 3; ++k)
            {
                const float rr = r - (float)k * gap;
                if (rr < start_r)
                    continue;
                const float trail = k == 0 ? 1.0f : (k == 1 ? 0.52f : 0.26f);
                const float peak =
                    0.32f * rp.strength * fade * trail * view_a;
                if (peak <= 0.002f)
                    continue;
                // Vertex-interpolated bell band, matching the soft ambient
                // blooms rather than a hard 1px ring.
                const float band =
                    std::max(ui_px(6.0f),
                             thickness * (1.15f + 0.95f * rp.strength)) *
                    (k == 0 ? 1.0f : 0.82f);
                soft_ring(dl, centre, rr, band, accent, peak, 160);
            }
        }

        // The timer track and clockwise fill stay crisp, just inside the
        // ring.
        const float arc_r = radius * pulse * 0.90f;
        dl->AddCircle(centre, arc_r, ui_accent_u32(0.10f * view_a), 96,
                      thickness * 0.72f);
        if (p > 0.001f)
        {
            const float head = kTop + kTau * p;
            const ImU32 arc_col =
                ui_with_alpha(ui_accent_text_u32(), 0.96f * view_a);
            dl->PathArcTo(centre, arc_r, kTop, head, 96);
            dl->PathStroke(ui_with_alpha(ui_accent_text_u32(),
                                        0.16f * view_a),
                           thickness * 2.4f, 0);
            dl->PathArcTo(centre, arc_r, kTop, head, 96);
            dl->PathStroke(arc_col, thickness, 0);
            // Leading-edge spark: a tight bloom plus a bright dot so the
            // progress tip reads even over the expanding ripples.
            const ImVec2 tip(centre.x + std::cos(head) * arc_r,
                             centre.y + std::sin(head) * arc_r);
            soft_glow(dl, tip, thickness * (2.1f + 0.5f * bass),
                      ImVec4(accent.x, accent.y, accent.z, 1.0f),
                      (0.28f + 0.18f * loader.beat) * view_a, 3, 24);
            dl->AddCircleFilled(tip, thickness * 0.58f,
                                ui_with_alpha(ui_accent_text_u32(),
                                              0.98f * view_a),
                                14);
        }
        // The core is the drop point: it flashes briefly on a high note.
        const float core =
            radius * (0.10f + 0.035f * loader.beat +
                      0.020f * loader.pluck + 0.060f * anim.circle_drop) *
            pulse;
        dl->AddCircleFilled(
            centre, core,
            ui_with_alpha(ui_accent_text_u32(),
                          (0.24f + 0.25f * loader.beat +
                           0.35f * anim.circle_drop) *
                              view_a),
            24);
    }

    if (loader.hit)
    {
        // The track and fill vanish at completion; only this short expansion
        // and the NOW label remain, then they fade too.
        const float flash = loader.flash;
        soft_glow(dl, centre, radius * (1.10f + 0.50f * (1.0f - flash)),
                  accent, (0.16f * flash + 0.04f * loader.beat) * view_a, 4,
                  48);
        dl->AddCircle(centre, radius * (0.60f + 0.50f * (1.0f - flash)),
                      ui_with_alpha(ui_accent_text_u32(),
                                    0.75f * flash * view_a),
                      64, thickness);
        const char *label = "NOW";
        const float label_s = clampf(size * 0.24f, 11.0f, 15.0f);
        const float label_w = measure(g_ui_fonts.body, label_s, label);
        dl->AddText(g_ui_fonts.body, label_s,
                    ImVec2(centre.x - label_w * 0.5f,
                           centre.y - label_s * 0.55f),
                    ui_with_alpha(ui_accent_text_u32(),
                                  0.95f * flash * view_a),
                    label);
    }

    if (motion && loader.moving)
        animating = true;
}

} // namespace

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

    ImGuiIO &io = ImGui::GetIO();
    const UiMetrics &m = ui_m();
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

        const float pad = std::max(ui_px(24.0f), std::min(w, h) * 0.045f);
        const bool split = w >= 1080.0f && w > h * 0.90f;
        const float cover_col_w = split ? w * 0.40f : 0.0f;
        const float lyrics_x = split ? cover_col_w : 0.0f;
        const float lyrics_w = split ? w - cover_col_w : w;
        const float max_text_w = std::min(lyrics_w - pad * 2.0f, lyrics_w * 0.90f);
        const float focal_y = h * 0.455f;
        const ImVec2 focal(lyrics_x + lyrics_w * 0.5f, focal_y);

        // ---- Resolve the track + payload, exactly like the docked panel ----
        const Track display = lyrics_display_track(state);
        auto snap = std::atomic_load(&state.lyrics);
        const bool has_payload = snap && snap->track_id == display.id;
        const bool no_lyrics_only =
            has_payload && (snap->lyrics.none || snap->lyrics.lines.empty());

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

        // Seek target survives the chrome fading out mid-drag.
        static float s_seek = -1.0f;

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

        if (g_imm.pulse > 0.002f && motion)
        {
            g_imm.pulse *= std::exp(-kPulseDecay * dt);
            if (g_imm.pulse < 0.002f)
                g_imm.pulse = 0.0f;
            animating = true;
        }
        else if (!motion)
            g_imm.pulse = 0.0f;

        const float glow_r = std::min(w, h) * 0.46f;
        soft_glow(dl, focal, glow_r,
                  accent, (0.030f + g_imm.pulse * 0.045f + 0.020f * au.bass +
                           0.025f * au.beat) * view_a);
        soft_glow(dl, focal, glow_r * 0.72f,
                  accent, (0.022f + g_imm.pulse * 0.030f + 0.014f * au.mid +
                           0.018f * au.beat) * view_a);
        if (g_imm.pulse > 0.0f || reactive)
        {
            const float ring = 0.70f + 0.03f * g_imm.pulse + 0.02f * au.beat;
            dl->AddCircle(focal, glow_r * ring,
                          ui_accent_u32((0.06f * g_imm.pulse + 0.035f * au.beat +
                                         0.020f * au.bass) * view_a),
                          96, ui_px(1.5f));
        }

        // ---- Covers ----
        // Split layouts keep the sharp cover in the left column; a track with
        // no lyrics uses the larger card and glides from that column to the
        // centre of the window. Narrow layouts only draw the card while there
        // are no lyrics to show.
        const float column_cx = cover_col_w * 0.5f;
        const float centre_cx = w * 0.5f;
        const float cover_x =
            split ? column_cx + (centre_cx - column_cx) * clampf(g_imm.cover_center, 0.0f, 1.0f)
                  : centre_cx;
        const bool cover_card = no_lyrics_only || g_imm.switch_next_card || !split;
        const bool cover_visible =
            !display.id.empty() &&
            (split || no_lyrics_only || g_imm.switch_next_card || !has_payload ||
             !snap->lyrics.ok);
        auto draw_cover_at = [&](const Track &t, bool card, float cx, float alpha,
                                 float y_shift) {
            if (card)
                draw_cover_card(dl, t, ImVec2(cx, focal_y), w, h, alpha, y_shift);
            else
                draw_cover_column(dl, t, ImVec2(cx, h * 0.43f), cover_col_w, h, alpha,
                                  y_shift);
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
                              view_a, -h * out_p);
                draw_cover_at(display, cover_card, cover_x, view_a,
                              h * (1.0f - in_p));
            }
            else
                draw_cover_at(display, cover_card, cover_x, view_a, 0.0f);
            g_imm.cover_x = cover_x;
            g_imm.cover_card = cover_card;

            // Clicking the artwork leaves the immersive view, mirroring the
            // docked panel's art (which enters it).
            ImVec2 ap0, ap1;
            if (cover_card)
            {
                const float s = std::min(w, h);
                const float art = std::min(s * 0.48f, std::min(w * 0.44f, 520.0f));
                ap0 = ImVec2(cover_x - art * 0.5f, focal_y - art * 0.62f);
                ap1 = ImVec2(ap0.x + art, ap0.y + art);
            }
            else
            {
                const float art =
                    std::min(std::min(cover_col_w * 0.86f, h * 0.56f), 560.0f);
                const ImVec2 cc(cover_x, h * 0.43f);
                ap0 = ImVec2(cc.x - art * 0.5f, cc.y - art * 0.55f);
                ap1 = ImVec2(ap0.x + art, ap0.y + art);
            }
            if (!transitioning)
            {
                ImGui::SetCursorScreenPos(ap0);
                ImGui::InvisibleButton("##immersive_cover",
                                       ImVec2(ap1.x - ap0.x, ap1.y - ap0.y));
                if (ImGui::IsItemHovered())
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (ImGui::IsItemClicked())
                    ui_toggle_immersive_lyrics(state);
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                    ImGui::OpenPopup("TrackContextMenu");
            }
        }

        // ---- Lyrics ----
        ImFont *font = g_ui_fonts.semibold;
        const float active_pref = clampf(h * 0.075f * m.text_scale, 30.0f,
                                         h * 0.16f);

        bool show_message = false;
        bool draw_cover = false;
        std::string message;
        std::string note;

        if (display.id.empty())
        {
            show_message = true;
            message = "Nothing playing.";
        }
        else if (!has_payload)
        {
            draw_cover = true;
            if (state.lyrics_loading.load())
                note = "Loading lyrics";
        }
        else if (!snap->lyrics.ok)
        {
            draw_cover = true;
            note = "Couldn't load lyrics";
        }
        else if (snap->lyrics.none || snap->lyrics.lines.empty())
        {
            draw_cover = true;
        }

        const Lyrics *lx = has_payload ? &snap->lyrics : nullptr;

        if (draw_cover)
        {
            const bool centered_cover = !split || no_lyrics_only;
            const float note_x = centered_cover ? cover_x : focal.x;
            if (!note.empty())
            {
                const float ns = std::max(12.0f, std::min(16.0f, h * 0.016f));
                const float nw = measure(g_ui_fonts.body, ns, note);
                dl->AddText(g_ui_fonts.body, ns,
                            ImVec2(note_x - nw * 0.5f,
                                   focal.y +
                                       (centered_cover ? std::min(w, h) * 0.33f : 0.0f)),
                            ui_with_alpha(ui_text_dim_u32(), 0.62f * view_a), note.c_str());
            }
            if (state.lyrics_loading.load() && motion)
            {
                const float dot_y = (split && !no_lyrics_only)
                                        ? focal.y + ui_px(32.0f)
                                        : focal.y + std::min(w, h) * 0.37f;
                for (int i = 0; i < 3; ++i)
                {
                    const float ph = (float)now * 2.6f - (float)i * 0.6f;
                    const float a = 0.20f + 0.50f * (0.5f + 0.5f * std::sin(ph));
                    const float dx = ((float)i - 1.0f) * ui_px(14.0f);
                    dl->AddCircleFilled(ImVec2(note_x + dx, dot_y + std::sin(ph) * ui_px(2.0f)),
                                        ui_px(3.2f), ui_accent_u32(a * view_a), 14);
                }
                animating = true;
            }
        }
        else if (show_message)
        {
            TextLayout msg = layout_text(font, message, max_text_w * 0.8f,
                                         active_pref * 0.46f, 20.0f);
            draw_rows(dl, font, msg, focal,
                      ui_text_dim_u32(), 0.85f * view_a, 1.0f, 0.0f);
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
                    if (blank(line))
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
                    g_imm.unsynced_scroll - io.MouseWheel * ui_px(64.0f), 0.0f,
                    max_scroll);
                animating = true;
            }
            const float scroll = g_imm.unsynced_scroll;

            float y = overflow ? (pad - scroll) : (h - total_h) * 0.5f;
            const float edge = std::max(ui_px(42.0f), h * 0.09f);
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
            const std::vector<int> active_group =
                immersive_active_group(*lx, state, player);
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
                blank(lx->lines[center_idx]))
                center_idx = next_nonempty_index(*lx, center_idx < 0 ? 0 : center_idx);
            auto is_active_line = [&active_group](int i) {
                return std::find(active_group.begin(), active_group.end(), i) !=
                       active_group.end();
            };

            if (center_idx >= 0)
            {
                // Ease toward the active line (~300 ms feel). A seek that jumps
                // several lines scrolls through them instead of cutting.
                if (!motion || g_imm.scroll < 0.0f)
                    g_imm.scroll = (float)center_idx;
                else
                {
                    const float k = 1.0f - std::exp(-7.5f * dt);
                    const float before = g_imm.scroll;
                    g_imm.scroll += ((float)center_idx - g_imm.scroll) * k;
                    if (std::fabs((float)center_idx - g_imm.scroll) < 0.002f)
                        g_imm.scroll = (float)center_idx;
                    if (std::fabs(g_imm.scroll - before) > 0.0004f)
                        animating = true;
                }

                // Every lyric line keeps one font size. The active line is
                // marked by colour and by the growing letter at the karaoke
                // front, not by zooming neighbours in and out.
                float uniform_size = active_pref;
                const float uniform_floor = std::max(18.0f, active_pref * 0.5f);
                int display_rows = 1;
                {
                    const float step = std::max(1.0f, active_pref * 0.035f);
                    while (uniform_size > uniform_floor)
                    {
                        float widest = 0.0f;
                        display_rows = 1;
                        for (int k = 0; k < (int)lx->lines.size(); ++k)
                        {
                            const bool word_line =
                                k < (int)lx->rich.size() &&
                                !lx->rich[(std::size_t)k].words.empty();
                            const std::vector<std::string> parts =
                                word_line ? std::vector<std::string>{lx->lines[(std::size_t)k]}
                                          : display_verses(lx->lines[(std::size_t)k]);
                            if (parts.size() > 1)
                                display_rows = 2;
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

                // Translation for the focal line. It sits under the active
                // lyric in a frosted-glass pill and deliberately has no
                // karaoke/glow pass of its own. Reserve its height in the
                // scroll pitch so it never collides with the next line.
                const bool has_translation =
                    state.settings.lyrics_immersive_translations && !preview &&
                    center_idx < (int)lx->rich.size() &&
                    !lx->rich[(std::size_t)center_idx].translation.empty();
                TextLayout trans_lay;
                float trans_gap = 0.0f;
                float trans_pill_h = 0.0f;
                if (has_translation)
                {
                    const float trans_size =
                        clampf(uniform_size * 0.40f, 15.0f, 28.0f);
                    const float trans_max_w = std::max(80.0f, max_text_w * 0.86f);
                    trans_lay = layout_text(g_ui_fonts.medium,
                                            lx->rich[(std::size_t)center_idx].translation,
                                            trans_max_w, trans_size,
                                            std::max(13.0f, trans_size * 0.85f));
                    trans_gap = ui_px(11.0f);
                    trans_pill_h = trans_lay.height + ui_px(18.0f);
                }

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

                float pitch = uniform_size *
                              (1.26f * (float)display_rows + 0.66f);
                if (g_imm.energy_pocket > 0.0f)
                {
                    // Open a real pocket between lyric rows so the ring never
                    // sits on top of the text.
                    const float wanted_h = energy_band_height(uniform_size);
                    const float full_pitch =
                        std::max(pitch, wanted_h + uniform_size * 1.26f +
                                            ui_px(22.0f));
                    pitch += (full_pitch - pitch) *
                             smooth_unit(g_imm.energy_pocket);
                }
                if (has_translation)
                {
                    // Reserve a real gap below the glass card. Measuring the
                    // focal line instead of assuming one row also covers a
                    // wrapped translation/original pair.
                    float active_h = uniform_size * 1.26f;
                    if (center_idx >= 0 &&
                        center_idx < (int)lx->lines.size())
                    {
                        const TextLayout active_lay =
                            lyric_line_layout(*lx, center_idx, font, max_text_w,
                                              uniform_size);
                        active_h = active_lay.height;
                    }
                    const float min_pitch =
                        active_h * 0.5f + trans_gap + trans_pill_h +
                        ui_px(30.0f) + uniform_size * 0.5f;
                    pitch = std::max(pitch, min_pitch);
                }

                // Drawn before the glyphs and translation card, inside the
                // pitch pocket reserved above. "Off" skips it entirely.
                if (effects_enabled)
                    draw_energy_circle(dl, energy, g_imm, wp,
                                       lyrics_x + pad * 0.45f, w - pad * 0.65f,
                                       focal.y, uniform_size, view_a, motion,
                                       animating);

                const double tplay = lyrics_playback_time(state, player) -
                                     state.settings.lyrics_offset;
                const int lo = std::max(0, (int)std::floor(g_imm.scroll) - 3);
                const int hi = std::min((int)lx->lines.size() - 1,
                                        (int)std::ceil(g_imm.scroll) + 3);
                float active_line_h = 0.0f;
                float active_line_center_y = 0.0f;
                float active_line_alpha = 0.0f;
                for (int i = lo; i <= hi; ++i)
                {
                    if (blank(lx->lines[i]))
                        continue;
                    const float d = (float)i - g_imm.scroll;
                    // Opacity still falls off with distance, but the font
                    // size is fixed so a line never looks pre-highlighted
                    // just because it is sliding toward the centre.
                    const float focus = clampf(1.0f - std::fabs(d) * 0.55f, 0.0f, 1.0f);
                    const float f2 = focus * focus;
                    float alpha =
                        (preview ? 0.60f : 1.0f) * (0.08f + 0.92f * f2) * view_a;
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
                    // Every row in the simultaneous group is fully active:
                    // providers use adjacent/equal timestamps for two singers,
                    // and both need the accent sweep instead of only the top
                    // row being lit.
                    const bool is_active = !preview && is_active_line(i);
                    if (is_active)
                        alpha = std::max(alpha, view_a * reveal);

                    const bool word_line =
                        i < (int)lx->rich.size() &&
                        !lx->rich[(std::size_t)i].words.empty();
                    const double line_end_at = effective_end_time(*lx, i);
                    // Word timings can outlast the line's own end (provider
                    // gaps, split singers); the syllable currently being sung
                    // must stay active until the last word really ends.
                    double sing_end = line_end_at;
                    if (word_line && !lx->rich[(std::size_t)i].words.empty())
                    {
                        const double last_word_end =
                            lx->rich[(std::size_t)i].words.back().end_ms / 1000.0;
                        if (last_word_end > sing_end)
                            sing_end = last_word_end;
                    }
                    const double handoff_end =
                        sing_end > 0.0 ? sing_end : inferred_line_end(*lx, i);
                    const bool finished =
                        !preview && handoff_end > 0.0 && tplay >= handoff_end;
                    // A word-timed line keeps its per-letter sweep and glow
                    // until its own last word ends, even after the next line
                    // has taken the active role (provider timings overlap). This
                    // carries the last letter's glow up the screen instead of
                    // cutting it at the handoff.
                    const bool still_singing =
                        word_line && !preview &&
                        tplay >= effective_start_time(*lx, i) &&
                        (sing_end <= 0.0 || tplay <= sing_end + 0.30);
                    if (still_singing)
                        alpha = std::max(alpha, view_a * 0.55f);

                    // After the last syllable ends, the glow follows the verse
                    // up: d runs 0 (focal) to -1 (one line above), so the halo
                    // fades with the upward motion instead of a timer.
                    float glow_tail = 0.0f;
                    if (word_line && !preview && tplay >= sing_end && d > -1.4f)
                        glow_tail = clampf((1.4f + d) / 1.4f, 0.0f, 1.0f);
                    if (glow_tail > 0.0f)
                        alpha = std::max(alpha, view_a * (0.34f + 0.21f * glow_tail));

                    // Already-sung lines keep the accent tint so the view reads
                    // as a transcript. The tint follows the verse as it slides
                    // up (and the line's own end time), so the colour keeps
                    // animating instead of snapping once the line is passed.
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
                        // Cooling handoff: start at the active brightness and
                        // settle to the read-line floor over 0.45 s.
                        const float cool =
                            clampf((float)((tplay - handoff_end) / 0.45), 0.0f, 1.0f);
                        alpha = std::max(alpha, view_a * (0.55f - 0.21f * cool));
                        read_t = std::max(read_t, cool);
                    }
                    else if (read_t > 0.0f)
                        alpha = std::max(alpha, view_a * 0.34f * read_t);
                    // Read lines keep the full accent colour (dimmed only by
                    // alpha): finishing the sweep and becoming "past" is a
                    // fade, not a colour snap. Upcoming lines stay neutral.
                    const ImU32 row_col =
                        (is_active || finished || read_t > 0.0f)
                            ? ui_accent_text_u32()
                            : ui_text_dim_u32();
                    TextLayout lay = lyric_line_layout(*lx, i, font, max_text_w,
                                                       uniform_size);
                    const float size = lay.size;
                    bool drew_words = false;
                    const ImVec2 line_center(focal.x,
                                             focal.y + d * pitch +
                                                 (1.0f - reveal) * ui_px(16.0f));
                    if (is_active)
                    {
                        // A soft accent halo makes the whole simultaneous row
                        // read as "being sung", even before its sweep arrives.
                        // Non-focal singers get a slightly stronger halo so a
                        // line below the focal one does not disappear into the
                        // normal distance fade.
                        const ImU32 glow_col = ui_accent_text_u32();
                        const float o = ui_px(1.8f) + 1.6f * g_imm.pulse;
                        const float ga = (i == center_idx ? 0.05f : 0.10f) *
                                         view_a * reveal;
                        float gy = line_center.y - lay.height * 0.5f;
                        for (const TextRow &grow : lay.rows)
                        {
                            if (grow.text.empty())
                            {
                                gy += lay.line_h;
                                continue;
                            }
                            const float gw = measure(font, size, grow.text);
                            const float gx = focal.x - gw * 0.5f;
                            dl->AddText(font, size, ImVec2(gx - o, gy),
                                        ui_with_alpha(glow_col, ga), grow.text.c_str());
                            dl->AddText(font, size, ImVec2(gx + o, gy),
                                        ui_with_alpha(glow_col, ga), grow.text.c_str());
                            dl->AddText(font, size, ImVec2(gx, gy - o),
                                        ui_with_alpha(glow_col, ga), grow.text.c_str());
                            dl->AddText(font, size, ImVec2(gx, gy + o),
                                        ui_with_alpha(glow_col, ga), grow.text.c_str());
                            gy += lay.line_h;
                        }
                    }
                    if (i == center_idx)
                    {
                        active_line_h = lay.height;
                        active_line_center_y = line_center.y;
                        active_line_alpha = alpha;
                    }
                    float karaoke = -1.0f;
                    float row_glow = is_active ? (0.22f + 0.38f * g_imm.pulse) : 0.0f;
                    float unsung_tint =
                        is_active ? (i == center_idx ? 0.45f : 1.0f) : 0.0f;
                    // Line-timed lyrics use a simulated sweep. Keep it running
                    // past the hand-off until the wipe actually reaches the last
                    // glyph, while the line rises — same treatment as the real
                    // word timings get above.
                    if (!word_line && !preview && !lyric_intro &&
                        tplay >= effective_start_time(*lx, i))
                    {
                        const float kf = line_karaoke_fraction(*lx, i, tplay);
                        const float rise = clampf((1.4f + d) / 1.4f, 0.0f, 1.0f);
                        if (is_active || (rise > 0.0f && (kf < 0.999f || finished)))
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
                    if ((is_active || still_singing || glow_tail > 0.0f) &&
                        i < (int)lx->rich.size())
                        drew_words = draw_words_app(
                            dl, font, size, line_center, max_text_w, lx->rich[(size_t)i],
                            tplay, effective_start_time(*lx, i),
                            effective_end_time(*lx, i), alpha, glow_tail,
                            lay.line_h);
                    if (!drew_words)
                        draw_rows(dl, font, lay, line_center, row_col,
                                  alpha, 1.0f, row_glow, karaoke, unsung_tint);
                }

                // Liquid-glass translation card. It is static: only the
                // original lyric receives the per-letter karaoke sweep.
                if (has_translation && active_line_h > 0.0f)
                {
                    const std::string &tr_text =
                        lx->rich[(std::size_t)center_idx].translation;
                    if (g_imm.trans_key != tr_text)
                    {
                        g_imm.trans_key = tr_text;
                        g_imm.trans_since = now;
                    }
                    const float tr_t = ease_out(clampf(
                        (float)((now - g_imm.trans_since) / 0.30), 0.0f, 1.0f));
                    if (tr_t < 1.0f)
                        animating = true;

                    float trans_w = 0.0f;
                    for (const TextRow &row : trans_lay.rows)
                        trans_w = std::max(trans_w,
                                           measure(g_ui_fonts.medium, trans_lay.size,
                                                   row.text));
                    const float pad_x = ui_px(22.0f);
                    const float pad_y = ui_px(9.0f);
                    const float pill_w =
                        std::min(max_text_w * 0.94f,
                                 std::max(ui_px(132.0f), trans_w + pad_x * 2.0f));
                    const float pill_h = trans_lay.height + pad_y * 2.0f;
                    const float slide = (1.0f - tr_t) * ui_px(8.0f);
                    const ImVec2 p0(focal.x - pill_w * 0.5f,
                                    active_line_center_y + active_line_h * 0.5f +
                                        trans_gap + slide);
                    const ImVec2 p1(p0.x + pill_w, p0.y + pill_h);
                    const float rounding = pill_h * 0.5f;
                    const float ga = clampf(active_line_alpha, 0.0f, 1.0f) * tr_t;

                    // Soft drop shadow, theme wash, accent rim, and a hairline
                    // top catch: the same glass language the app's popups use.
                    dl->AddRectFilled(ImVec2(p0.x + ui_px(2.0f), p0.y + ui_px(4.0f)),
                                      ImVec2(p1.x + ui_px(2.0f), p1.y + ui_px(4.0f)),
                                      ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.16f * ga),
                                      rounding);
                    dl->AddRectFilled(p0, p1,
                                      ui_with_alpha(ui_overlay_u32(1.0f), 0.085f * ga),
                                      rounding);
                    dl->AddRectFilled(p0, p1,
                                      ui_with_alpha(ui_accent_u32(1.0f), 0.05f * ga),
                                      rounding);
                    dl->AddRect(p0, p1,
                                ui_with_alpha(ui_accent_text_u32(), 0.18f * ga),
                                rounding, ImDrawFlags_None, ui_px(1.0f));
                    dl->AddRectFilled(
                        ImVec2(p0.x + rounding * 0.58f, p0.y + ui_px(1.0f)),
                        ImVec2(p1.x - rounding * 0.58f, p0.y + ui_px(1.6f)),
                        ui_with_alpha(IM_COL32(255, 255, 255, 255),
                                      (ui_theme_is_light() ? 0.50f : 0.11f) * ga),
                        ui_px(0.6f));

                    const ImU32 text_col =
                        lerp_col(ui_text_u32(), ui_accent_text_u32(), 0.10f);
                    float ty = p0.y + (pill_h - trans_lay.height) * 0.5f;
                    for (const TextRow &row : trans_lay.rows)
                    {
                        const float rw =
                            measure(g_ui_fonts.medium, trans_lay.size, row.text);
                        dl->AddText(g_ui_fonts.medium, trans_lay.size,
                                    ImVec2(focal.x - rw * 0.5f, ty),
                                    ui_with_alpha(text_col, 0.88f * ga),
                                    row.text.c_str());
                        ty += trans_lay.line_h;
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
                const float ty = h - pad - l.bottom_safe - ui_px(40.0f);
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
            const float top_h = std::max(ui_px(96.0f), h * 0.16f);
            const float bot_h = std::max(ui_px(128.0f), h * 0.20f);
            dl->AddRectFilledMultiColor(
                wp, ImVec2(wp.x + w, wp.y + top_h),
                ui_with_alpha(ui_col(ui_c().bg), 0.62f * ca),
                ui_with_alpha(ui_col(ui_c().bg), 0.62f * ca),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f));
            dl->AddRectFilledMultiColor(
                ImVec2(wp.x, wp.y + h - bot_h), ImVec2(wp.x + w, wp.y + h),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f),
                ui_with_alpha(ui_col(ui_c().bg), 0.0f),
                ui_with_alpha(ui_col(ui_c().bg), 0.72f * ca),
                ui_with_alpha(ui_col(ui_c().bg), 0.72f * ca));

            // Top-left now-playing block.
            const float title_base = 20.0f;
            const float artist_base = 14.0f;
            const float meta_base = 11.0f;
            const float text_x = pad;
            const float max_title_w = std::max(80.0f, w - pad * 2.0f);
            const std::string title =
                ui_ellipsize(g_ui_fonts.medium, title_base,
                             display.title.empty() ? "Nothing playing" : display.title,
                             max_title_w);
            const std::string artist =
                ui_ellipsize(g_ui_fonts.body, artist_base, display.artist, max_title_w);
            const float meta_y = pad * 0.62f;
            const float dot_r = ui_px(2.4f);
            dl->AddCircleFilled(ImVec2(text_x + dot_r, meta_y + meta_base * m.text_scale * 0.55f),
                                dot_r, ui_with_alpha(ui_accent_text_u32(), 0.85f * ca), 10);
            dl->AddText(g_ui_fonts.medium, meta_base * m.text_scale,
                        ImVec2(text_x + dot_r * 3.0f, meta_y),
                        ui_with_alpha(ui_accent_text_u32(), 0.75f * ca), "NOW PLAYING");
            dl->AddText(g_ui_fonts.medium, title_base * m.text_scale,
                        ImVec2(text_x, meta_y + meta_base * m.text_scale * 1.7f),
                        ui_with_alpha(ui_text_u32(), ca), title.c_str());
            if (!artist.empty())
                dl->AddText(g_ui_fonts.body, artist_base * m.text_scale,
                            ImVec2(text_x, meta_y + meta_base * m.text_scale * 1.7f +
                                              title_base * m.text_scale * 1.38f),
                            ui_with_alpha(ui_text_dim_u32(), ca), artist.c_str());

            // Progress + transport.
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
            const bool have_dur = duration > 0.0f;

            const float bar_w = std::max(20.0f, w - pad * 2.0f);
            const float bar_x = pad;
            // Same dock safe band as the main bar: without this the immersive
            // transport and seek bar land inside the shell's bottom hot zone
            // and every click goes to the desktop instead of the app.
            const float bar_y = h - pad - ui_px(12.0f) - l.bottom_safe;
            const float ctrl_y = bar_y - ui_px(40.0f);
            const float time_y = bar_y - ui_px(26.0f);

            // Times.
            dl->AddText(g_ui_fonts.body, 13.0f * m.text_scale,
                        ImVec2(bar_x, time_y),
                        ui_with_alpha(ui_text_muted_u32(), ca), fmt_time((int)current).c_str());
            const std::string dur_s = have_dur ? fmt_time((int)duration) : "--:--";
            const float dur_w = measure(g_ui_fonts.body, 13.0f * m.text_scale, dur_s);
            dl->AddText(g_ui_fonts.body, 13.0f * m.text_scale,
                        ImVec2(bar_x + bar_w - dur_w, time_y),
                        ui_with_alpha(ui_text_muted_u32(), ca), dur_s.c_str());

            // Seek bar (disabled while a crossfade owns both players).
            const float bar_h = ui_px(4.0f);
            const float frac = have_dur ? clampf(current / duration, 0.0f, 1.0f) : 0.0f;
            dl->AddRectFilled(ImVec2(bar_x, bar_y), ImVec2(bar_x + bar_w, bar_y + bar_h),
                              ui_with_alpha(ui_overlay_u32(0.16f), ca), bar_h * 0.5f);
            if (frac > 0.0f)
                dl->AddRectFilled(ImVec2(bar_x, bar_y),
                                  ImVec2(bar_x + bar_w * frac, bar_y + bar_h),
                                  ui_with_alpha(ui_accent_u32(1.0f), ca), bar_h * 0.5f);

            if (ca > 0.15f && have_dur)
            {
                ImGui::SetCursorScreenPos(ImVec2(bar_x, bar_y - ui_px(9.0f)));
                ImGui::InvisibleButton("##lyrics_immersive_seek",
                                       ImVec2(bar_w, ui_px(22.0f)));
                const bool hov = ImGui::IsItemHovered();
                const bool act = ImGui::IsItemActive();
                if (fading)
                {
                    s_seek = -1.0f;
                    if (hov)
                        ImGui::SetTooltip("Seeking is unavailable during a crossfade");
                }
                else if (act)
                {
                    float t = clampf((io.MousePos.x - bar_x) / std::max(1.0f, bar_w), 0.0f, 1.0f);
                    s_seek = t * duration;
                    if (hov || act)
                        ImGui::SetTooltip("%s", fmt_time((int)s_seek).c_str());
                }
                else if (s_seek >= 0.0f)
                {
                    player.seek(s_seek);
                    s_seek = -1.0f;
                }
                if (hov || act)
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (hov || act)
                    dl->AddCircleFilled(ImVec2(bar_x + bar_w * frac, bar_y + bar_h * 0.5f),
                                        act ? ui_px(6.5f) : ui_px(5.0f),
                                        ui_with_alpha(ui_accent_u32(1.0f), ca), 16);
            }
            else if (s_seek >= 0.0f && !fading)
            {
                // Chrome hid between press and release: don't strand the seek.
                player.seek(s_seek);
                s_seek = -1.0f;
            }

            // Transport, centred.
            const float transport = std::min(ui_px(44.0f), h * 0.07f);
            const float side = transport * 0.72f;
            const float gap = ui_px(28.0f);
            const float cx = w * 0.5f;
            draw_transport_button(state, "##imm_prev", UiIcon::Prev,
                                  ImVec2(cx - transport * 0.5f - gap - side * 0.5f, ctrl_y),
                                  side, false, ca, "Previous");
            draw_transport_button(state, state.playing ? "##imm_pause" : "##imm_play",
                                  state.playing ? UiIcon::Pause : UiIcon::Play,
                                  ImVec2(cx, ctrl_y), transport, true, ca,
                                  state.playing ? "Pause" : "Play");
            draw_transport_button(state, "##imm_next", UiIcon::Next,
                                  ImVec2(cx + transport * 0.5f + gap + side * 0.5f, ctrl_y),
                                  side, false, ca, "Next");

            // Volume, bottom-right, when there is room.
            const float vol_w = std::min(ui_px(150.0f), w * 0.18f);
            if (w > ui_px(700.0f) && vol_w > ui_px(70.0f))
            {
                const int vol = state.crossfade_active
                                    ? state.crossfade_user_volume
                                    : (int)player.get_property_double("volume");
                const float v01 = clampf((float)(vol < 0 ? 0 : vol) / 100.0f, 0.0f, 1.0f);
                const float icon = ui_px(18.0f);
                const float vx = w - pad - vol_w - icon - ui_px(8.0f);
                const float vy = ctrl_y;
                ui_draw_icon(dl, UiIcon::Volume, ImVec2(vx + icon * 0.5f, vy),
                             icon, ui_with_alpha(ui_text_dim_u32(), ca), 1.5f);

                const float slider_x = vx + icon + ui_px(8.0f);
                const float slider_w = vol_w;
                const float track_h = ui_px(3.0f);
                dl->AddRectFilled(ImVec2(slider_x, vy - track_h * 0.5f),
                                  ImVec2(slider_x + slider_w, vy + track_h * 0.5f),
                                  ui_with_alpha(ui_overlay_u32(0.16f), ca), track_h * 0.5f);
                dl->AddRectFilled(ImVec2(slider_x, vy - track_h * 0.5f),
                                  ImVec2(slider_x + slider_w * v01, vy + track_h * 0.5f),
                                  ui_with_alpha(ui_accent_u32(1.0f), ca), track_h * 0.5f);
                dl->AddCircleFilled(ImVec2(slider_x + slider_w * v01, vy),
                                    ui_px(4.5f),
                                    ui_with_alpha(ui_accent_u32(1.0f), ca), 14);

                ImGui::SetCursorScreenPos(ImVec2(slider_x, vy - ui_px(10.0f)));
                ImGui::InvisibleButton("##imm_volume", ImVec2(slider_w, ui_px(20.0f)));
                if (ImGui::IsItemHovered() || ImGui::IsItemActive())
                {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    if (ImGui::IsItemActive())
                    {
                        const float t = clampf((io.MousePos.x - slider_x) /
                                                   std::max(1.0f, slider_w),
                                               0.0f, 1.0f);
                        state.volume_request = (int)std::lround(t * 100.0f);
                    }
                    ImGui::SetTooltip("%d%%", (int)std::lround(v01 * 100.0f));
                }
            }
        }

        // ---- One-time Esc hint ----
        const float hint_age = (float)(now - g_hint_start);
        if (hint_age < 5.0f)
        {
            float a = 1.0f;
            if (hint_age < 0.35f)
                a = hint_age / 0.35f;
            else if (hint_age > 4.2f)
                a = clampf((5.0f - hint_age) / 0.8f, 0.0f, 1.0f);
            const float y = h - pad - ui_px(106.0f) - l.bottom_safe;
            const std::string hint = "Esc to exit";
            const float tw = measure(g_ui_fonts.body, 13.0f * m.text_scale, hint);
            dl->AddText(g_ui_fonts.body, 13.0f * m.text_scale,
                        ImVec2((w - tw) * 0.5f, y),
                        ui_with_alpha(ui_text_muted_u32(), a * 0.9f), hint.c_str());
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
