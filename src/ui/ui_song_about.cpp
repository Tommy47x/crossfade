// Song "About" dialog: a cover-tinted card with the track's YouTube Music
// description, view count, publish date and category. Opened from the track
// context menu (lists, bottom bar and immersive lyrics all share it).
//
// The metadata arrives asynchronously from the backend while the card is
// already on screen, so long descriptions or a slow network never block the
// menu click that opened it.

#include "tasks.h"
#include "ui.h"
#include "ytdlp.h"
#include "texture.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_theme.h"
#include "power.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <vector>
#include <string>

namespace
{
struct AboutView
{
    Track track;
    bool loading = false;
    bool failed = false;
    std::string error;
    std::string description;
    std::string view_count;
    std::string publish_date;
    std::string category;
    std::string upload_date;
    std::string likes;
    int visible_comments = 5;
    bool extras_loading = false;
    std::vector<SongComment> comments;
    bool local = false;
    bool has_data = false;
    bool complete = false;
};

std::mutex g_mutex;
AboutView g_view;
Track g_pending;
bool g_has_pending = false;
bool g_open = false;
uint64_t g_epoch = 0;
size_t g_seen_comments = 0;
double g_comments_start = -1.0;
double g_typing_start = -1.0;
double g_body_start = -1.0;
double g_desc_start = -1.0;
bool g_closing = false;
double g_close_start = -1.0;
double g_opened_at = -1.0;

// Inline "About this song" shown inside the docked lyrics panel when the
// current track has no lyrics. Separate request/epoch state so it never
// conflicts with the context-menu dialog.
AboutView g_inline_view;
std::mutex g_inline_mutex;
uint64_t g_inline_epoch = 0;
double g_inline_body_start = -1.0;
double g_inline_desc_start = -1.0;
double g_inline_comments_start = -1.0;
size_t g_inline_seen_comments = 0;
double g_inline_typing_start = -1.0;

struct LikeCountAnim
{
    std::string raw;
    double start = -1.0;
    long long from = 0;
    long long to = 0;
};
LikeCountAnim g_like_anim;
LikeCountAnim g_inline_like_anim;

std::string format_count(const std::string &raw)
{
    long long value = std::atoll(raw.c_str());
    if (value <= 0)
        return {};
    char buf[48];
    if (value >= 1000000000LL)
        std::snprintf(buf, sizeof(buf), "%.1fB", value / 1000000000.0);
    else if (value >= 1000000LL)
        std::snprintf(buf, sizeof(buf), "%.1fM", value / 1000000.0);
    else if (value >= 1000LL)
        std::snprintf(buf, sizeof(buf), "%.1fK", value / 1000.0);
    else
        std::snprintf(buf, sizeof(buf), "%lld", value);
    return buf;
}

void apply_cached_about(AboutView &view, const SongAboutData &data)
{
    view.description = data.description;
    view.view_count = data.view_count;
    view.publish_date = data.publish_date;
    view.category = data.category;
    view.likes = data.likes;
    view.upload_date = data.upload_date;
    view.comments = data.comments;
    view.complete = data.complete;
    view.has_data = true;
}

void apply_fast_about(AboutView &view, const SongAboutData &data)
{
    if (!data.ok)
        return;
    view.has_data = true;
    view.description = data.description;
    view.view_count = data.view_count;
    view.publish_date = data.publish_date;
    view.category = data.category;
    // The fast pass normally omits likes/comments; keep anything the cache
    // already gave us until the slow extras pass returns.
    if (!data.likes.empty())
        view.likes = data.likes;
    if (!data.upload_date.empty())
        view.upload_date = data.upload_date;
    if (!data.comments.empty())
        view.comments = data.comments;
}

void apply_extra_about(AboutView &view, const SongAboutData &data)
{
    if (!data.ok)
        return;
    view.has_data = true;
    if (!data.likes.empty())
        view.likes = data.likes;
    if (!data.upload_date.empty())
        view.upload_date = data.upload_date;
    if (!data.comments.empty())
        view.comments = data.comments;
    view.complete = true;
}

SongAboutData about_snapshot(const AboutView &view)
{
    SongAboutData data;
    data.ok = view.has_data;
    data.description = view.description;
    data.view_count = view.view_count;
    data.publish_date = view.publish_date;
    data.category = view.category;
    data.likes = view.likes;
    data.upload_date = view.upload_date;
    data.comments = view.comments;
    data.complete = view.complete;
    return data;
}

std::string likes_text(const std::string &raw, LikeCountAnim &anim, bool &animating)
{
    if (raw.empty())
        return {};
    if (raw != anim.raw)
    {
        const long long prev = anim.raw.empty() ? 0 : anim.to;
        anim.raw = raw;
        anim.from = prev;
        anim.to = std::atoll(raw.c_str());
        anim.start = ImGui::GetTime();
    }
    if (anim.to <= 0)
        return format_count(raw);
    float t = 1.0f;
    if (ui_animations_enabled() && anim.start >= 0.0)
    {
        const float lt = (float)std::min(
            1.0, (ImGui::GetTime() - anim.start) / 0.65);
        t = 1.0f - std::exp2(-10.0f * lt);
        if (lt < 1.0f)
            animating = true;
    }
    const long long value =
        anim.from + (long long)std::llround((double)(anim.to - anim.from) * (double)t);
    return format_count(std::to_string(value));
}

std::string loading_status_text(const char *msg, double elapsed)
{
    const std::string full = msg ? msg : "";
    const int n = (int)std::min((double)full.size(), std::max(0.0, elapsed) * 24.0);
    std::string shown = full.substr(0, (size_t)std::max(0, n));
    if (n < (int)full.size())
        shown += "|";
    else
    {
        const int dots = 1 + ((int)(std::max(0.0, elapsed) * 2.5) % 3);
        shown += std::string((size_t)dots, '.');
    }
    return shown;
}

void draw_loading_status_line(const char *msg, double &clock, float alpha,
                              AppState *state)
{
    if (clock < 0.0)
        clock = ImGui::GetTime();
    const std::string shown = loading_status_text(msg, ImGui::GetTime() - clock);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ui_push_small();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                           std::max(1.0f, ImGui::GetContentRegionAvail().x));
    ImGui::TextColored(ui_c().text_muted, "%s", shown.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::PopStyleVar();
    if (ui_animations_enabled())
    {
        ui_anim_request();
        if (state)
            state->repaint_requested = true;
    }
}

// Fixed-height loading row for the inline About tab: the text types/cycles in
// place and the row always reserves its exact height, so the About section
// below never shifts when the extras finish loading.
void draw_loading_status_slot(const char *msg, double &clock, float height,
                              bool visible, AppState *state)
{
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::Dummy(ImVec2(avail, height));
    if (!visible)
        return;
    if (clock < 0.0)
        clock = ImGui::GetTime();
    const std::string shown = loading_status_text(msg, ImGui::GetTime() - clock);
    const UiMetrics &m = ui_m();
    const float fs = 20.0f * m.text_scale;
    const std::string clipped = ui_ellipsize(g_ui_fonts.body, 20.0f, shown, avail);
    const ImVec2 ts =
        g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0.0f, clipped.c_str());
    const float y = pos.y + std::max(0.0f, (height - ts.y) * 0.5f);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(pos, ImVec2(pos.x + avail, pos.y + height), true);
    dl->AddText(g_ui_fonts.body, fs, ImVec2(pos.x, y), ui_text_muted_u32(),
                clipped.c_str());
    dl->PopClipRect();
    if (ui_animations_enabled())
    {
        ui_anim_request();
        if (state)
            state->repaint_requested = true;
    }
}

void draw_cover(ImDrawList *dl, const std::string &url, ImVec2 pmin, ImVec2 pmax,
                float rounding, float alpha)
{
    const ImVec4 surface = ui_c().surface_hover;
    dl->AddRectFilled(pmin, pmax,
                      ImGui::GetColorU32(ImVec4(surface.x, surface.y, surface.z, alpha)),
                      rounding);
    if (url.empty())
        return;
    const TextureInfo ti = texture_info(url);
    if (!ti.id)
        return;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    if (!cover_uv(ti, pmax.x - pmin.x, pmax.y - pmin.y, u0, v0, u1, v1))
    {
        u0 = v0 = 0.0f;
        u1 = v1 = 1.0f;
    }
    dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, pmin, pmax, ImVec2(u0, v0),
                        ImVec2(u1, v1),
                        IM_COL32(255, 255, 255, (int)(255.0f * alpha)), rounding);
    dl->AddRect(pmin, pmax,
                ui_with_alpha(IM_COL32(255, 255, 255, 255), 0.08f * alpha), rounding, 0,
                1.0f);
}

struct AboutTextLink
{
    ImVec2 p0;
    ImVec2 p1;
    std::string url;
};

bool about_utf8_decode(const std::string &s, size_t i, uint32_t &cp, size_t &len)
{
    const size_t n = s.size();
    if (i >= n)
    {
        cp = 0;
        len = 0;
        return false;
    }
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80)
    {
        cp = c;
        len = 1;
        return true;
    }
    int need = 0;
    uint32_t val = 0;
    if ((c & 0xE0) == 0xC0)
    {
        need = 1;
        val = c & 0x1F;
    }
    else if ((c & 0xF0) == 0xE0)
    {
        need = 2;
        val = c & 0x0F;
    }
    else if ((c & 0xF8) == 0xF0)
    {
        need = 3;
        val = c & 0x07;
    }
    else
    {
        cp = 0xFFFD;
        len = 1;
        return false;
    }
    if (i + (size_t)need >= n)
    {
        cp = 0xFFFD;
        len = 1;
        return false;
    }
    for (int k = 1; k <= need; ++k)
    {
        const unsigned char b = (unsigned char)s[i + (size_t)k];
        if ((b & 0xC0) != 0x80)
        {
            cp = 0xFFFD;
            len = 1;
            return false;
        }
        val = (val << 6) | (b & 0x3F);
    }
    cp = val;
    len = (size_t)need + 1;
    return true;
}

bool about_is_emoji_or_pictograph(uint32_t cp)
{
    return (cp >= 0x1F000 && cp <= 0x1FAFF) ||
           (cp >= 0x2600 && cp <= 0x27BF) ||
           (cp >= 0x2B00 && cp <= 0x2BFF) ||
           (cp >= 0x2300 && cp <= 0x23FF) ||
           (cp >= 0xE0000 && cp <= 0xE007F) ||
           cp == 0x200D || cp == 0xFE0E || cp == 0xFE0F || cp == 0x20E3 ||
           cp == 0x200B || cp == 0x2060 || cp == 0xFFFD;
}

bool about_is_leading_bullet(uint32_t cp)
{
    if (cp == '?' || cp == 0xFFFD)
        return true;
    switch (cp)
    {
    case 0x2022: case 0x2023: case 0x2043: case 0x2219:
    case 0x25A0: case 0x25A1: case 0x25AA: case 0x25AB:
    case 0x25B6: case 0x25B8: case 0x25BA: case 0x25C6:
    case 0x25C7: case 0x25CB: case 0x25CF: case 0x25E6:
    case 0x27A2: case 0x27A4: case 0x27A5: case 0x27B6:
    case 0x2190: case 0x2192: case 0x27F6:
        return true;
    default:
        return false;
    }
}

std::string about_trim(const std::string &v)
{
    size_t a = 0, b = v.size();
    while (a < b && (v[a] == ' ' || v[a] == '\t')) ++a;
    while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t')) --b;
    return v.substr(a, b - a);
}

// Display-only cleanup for YouTube descriptions: drop unrenderable
// emoji/pictograph code points, normalize non-breaking spaces, trim orphaned
// leading "?"/bullet glyphs left behind, collapse repeated spaces and
// consecutive blank lines. Valid UTF-8 (Romanian, Cyrillic, punctuation) is
// copied through untouched.
std::string clean_about_description(const std::string &raw)
{
    std::string filtered;
    filtered.reserve(raw.size());
    for (size_t i = 0; i < raw.size();)
    {
        if (raw[i] == '\r')
        {
            ++i;
            continue;
        }
        uint32_t cp = 0;
        size_t len = 0;
        const bool ok = about_utf8_decode(raw, i, cp, len);
        if (!ok)
        {
            i += std::max<size_t>(1, len);
            continue;
        }
        if (cp == 0x00A0 || cp == 0x2007 || cp == 0x202F)
        {
            filtered.push_back(' ');
            i += len;
            continue;
        }
        if (about_is_emoji_or_pictograph(cp))
        {
            i += len;
            continue;
        }
        filtered.append(raw, i, len);
        i += len;
    }

    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= filtered.size())
    {
        size_t nl = filtered.find('\n', pos);
        const std::string raw_line = filtered.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? filtered.size() + 1 : nl + 1;

        std::string line = about_trim(raw_line);
        // Strip leading stray '?' or bullet symbols (possibly several).
        size_t p = 0;
        while (p < line.size())
        {
            size_t len = 0;
            uint32_t cp = 0;
            if (!about_utf8_decode(line, p, cp, len))
            {
                ++p;
                continue;
            }
            if (cp == ' ' || cp == '\t' || about_is_leading_bullet(cp))
            {
                p += len;
                continue;
            }
            break;
        }
        line = line.substr(p);
        // Collapse runs of spaces/tabs into one, then trim both ends.
        std::string clean;
        clean.reserve(line.size());
        bool prev_space = false;
        for (size_t i = 0; i < line.size();)
        {
            uint32_t cp = 0;
            size_t len = 0;
            if (!about_utf8_decode(line, i, cp, len))
                len = 1;
            if (cp == ' ' || cp == '\t')
            {
                if (!prev_space)
                    clean.push_back(' ');
                prev_space = true;
                i += len;
                continue;
            }
            prev_space = false;
            clean.append(line, i, len);
            i += len;
        }
        clean = about_trim(clean);
        lines.push_back(std::move(clean));
    }
    // Collapse multiple blank lines to at most one.
    std::vector<std::string> out_lines;
    bool last_blank = false;
    for (const std::string &l : lines)
    {
        const bool blank = l.empty();
        if (blank)
        {
            if (last_blank || out_lines.empty())
                continue;
            out_lines.push_back(std::string());
            last_blank = true;
        }
        else
        {
            out_lines.push_back(l);
            last_blank = false;
        }
    }
    while (!out_lines.empty() && out_lines.back().empty())
        out_lines.pop_back();
    std::string out;
    for (size_t i = 0; i < out_lines.size(); ++i)
    {
        if (i)
            out.push_back('\n');
        out += out_lines[i];
    }
    return out;
}

bool about_is_url_token(const std::string &tok)
{
    if (tok.size() >= 7)
    {
        std::string p = tok.substr(0, 7);
        for (char &c : p)
            c = (char)std::tolower((unsigned char)c);
        if (p == "http://")
            return true;
    }
    if (tok.size() >= 8)
    {
        std::string p = tok.substr(0, 8);
        for (char &c : p)
            c = (char)std::tolower((unsigned char)c);
        if (p == "https://")
            return true;
    }
    if (tok.size() >= 4)
    {
        std::string p = tok.substr(0, 4);
        for (char &c : p)
            c = (char)std::tolower((unsigned char)c);
        if (p == "www.")
            return true;
    }
    return false;
}

std::string about_url_target(const std::string &tok)
{
    std::string url = tok;
    while (!url.empty() && (url.back() == '.' || url.back() == ',' ||
                            url.back() == ';' || url.back() == ')' ||
                            url.back() == ']' || url.back() == '}' ||
                            url.back() == '!' || url.back() == '?'))
        url.pop_back();
    if (url.rfind("www.", 0) == 0)
        url = "https://" + url;
    return url;
}

// Wrapped, high-contrast description text with custom line spacing and
// inline accent styling for URLs/@handles. URLs are clickable in place.
void draw_about_description_text(const std::string &text, float width)
{
    if (text.empty() || width <= 1.0f)
        return;
    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;
    ImFont *font = g_ui_fonts.body;
    const float fs = 20.0f * m.text_scale;
    const float line_h = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, "Ag").y + 4.0f * ls;
    const float para_gap = 10.0f * ls;
    const float space_w = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, " ").x;
    const ImU32 ink = ui_theme_is_light()
                          ? ui_text_u32()
                          : ui_with_alpha(ui_text_u32(), 0.84f);
    const ImU32 link_col = ui_accent_text_u32();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float right = origin.x + width;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    std::vector<AboutTextLink> links;
    float y = origin.y;
    bool any = false;

    auto draw_piece = [&](const std::string &piece, float x, float py, bool link,
                          const std::string &url) {
        if (piece.empty())
            return;
        dl->AddText(font, fs, ImVec2(x, py), link ? link_col : ink, piece.c_str());
        if (link && !url.empty())
        {
            const float pw = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, piece.c_str()).x;
            links.push_back(AboutTextLink{ImVec2(x, py), ImVec2(x + pw, py + line_h), url});
        }
    };

    size_t pos = 0;
    while (pos <= text.size())
    {
        const size_t nl = text.find('\n', pos);
        const std::string line = text.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
        if (line.empty())
        {
            if (any)
                y += para_gap;
            continue;
        }

        std::vector<std::string> tokens;
        size_t i = 0;
        while (i < line.size())
        {
            while (i < line.size() && line[i] == ' ') ++i;
            if (i >= line.size())
                break;
            size_t j = i;
            while (j < line.size() && line[j] != ' ') ++j;
            tokens.push_back(line.substr(i, j - i));
            i = j;
        }

        float x = origin.x;
        bool line_has = false;
        for (const std::string &tok : tokens)
        {
            const float tw = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, tok.c_str()).x;
            if (line_has && x + space_w + tw > right)
            {
                y += line_h;
                x = origin.x;
                line_has = false;
            }
            if (!line_has && tw > width)
            {
                // Long unbroken token/URL: split into UTF-8-safe chunks that
                // fit the column.
                const bool link = about_is_url_token(tok) || tok[0] == '@';
                const std::string url = about_is_url_token(tok) ? about_url_target(tok) : "";
                size_t cp_pos = 0;
                while (cp_pos < tok.size())
                {
                    size_t end = cp_pos;
                    while (end < tok.size())
                    {
                        uint32_t cp = 0;
                        size_t len = 0;
                        if (!about_utf8_decode(tok, end, cp, len))
                            len = 1;
                        if (end + len > tok.size())
                            len = tok.size() - end;
                        const std::string cand = tok.substr(cp_pos, end + len - cp_pos);
                        if (end > cp_pos &&
                            font->CalcTextSizeA(fs, FLT_MAX, 0.0f, cand.c_str()).x > width)
                            break;
                        end += len;
                    }
                    if (end == cp_pos)
                    {
                        uint32_t cp = 0;
                        size_t len = 0;
                        if (!about_utf8_decode(tok, cp_pos, cp, len))
                            len = 1;
                        end = cp_pos + std::max<size_t>(1, len);
                    }
                    const std::string chunk = tok.substr(cp_pos, end - cp_pos);
                    draw_piece(chunk, origin.x, y, link, url);
                    y += line_h;
                    cp_pos = end;
                }
                any = true;
                continue;
            }
            if (line_has)
                x += space_w;
            const bool link = about_is_url_token(tok) || tok[0] == '@';
            const std::string url = about_is_url_token(tok) ? about_url_target(tok) : "";
            draw_piece(tok, x, y, link, url);
            x += tw;
            line_has = true;
        }
        if (line_has)
            y += line_h;
        any = true;
    }

    const float total_h = std::max(0.0f, y - origin.y);
    if (total_h > 0.0f)
        ImGui::Dummy(ImVec2(width, total_h));

    if (!links.empty())
    {
        const ImVec2 cmin = dl->GetClipRectMin();
        const ImVec2 cmax = dl->GetClipRectMax();
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        for (const AboutTextLink &hit : links)
        {
            if (mouse.x < hit.p0.x || mouse.x > hit.p1.x ||
                mouse.y < hit.p0.y || mouse.y > hit.p1.y ||
                mouse.y < cmin.y || mouse.y > cmax.y)
                continue;
            if (!ImGui::IsWindowHovered())
                continue;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                ui_open_external_url(hit.url);
            break;
        }
    }
}

void finish_close()
{
    g_closing = false;
    g_close_start = -1.0;
    g_open = false;
    ++g_epoch; // ignore an in-flight reply
    ImGui::CloseCurrentPopup();
}

void close_dialog()
{
    if (g_closing)
        return;
    g_closing = true;
    g_close_start = ImGui::GetTime();
    ui_anim_request();
}
} // namespace

void ui_song_about_request(const Track &track)
{
    g_pending = track;
    g_has_pending = true;
}

void draw_song_about(AppState &state)
{
    if (!g_has_pending && !g_open)
        return;

    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;

    // Dedicated host: gives OpenPopup/BeginPopupModal a stable ID scope and
    // guarantees the dialog sits above the panels, toasts and the immersive
    // lyrics takeover.
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##SongAboutHost", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar(2);

    if (g_has_pending)
    {
        g_has_pending = false;
        const bool is_yt = g_pending.id.rfind("local:", 0) != 0 &&
                           g_pending.id.size() == 11;
        SongAboutData cached;
        bool had_cache = false;
        if (is_yt)
            had_cache = load_about_cache(g_pending.id, cached) && cached.ok;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_view = AboutView{};
            g_view.track = g_pending;
            g_view.local = g_pending.id.rfind("local:", 0) == 0;
            g_view.visible_comments = 5;
            if (had_cache)
            {
                apply_cached_about(g_view, cached);
                g_view.loading = false;
                g_view.extras_loading = !cached.complete;
            }
            else
            {
                g_view.loading = is_yt;
                g_view.extras_loading = is_yt;
            }
            g_seen_comments = 0;
            g_comments_start = -1.0;
            g_typing_start = -1.0;
            g_body_start = -1.0;
            g_desc_start = -1.0;
        }
        g_like_anim = LikeCountAnim{};
        g_open = true;
        g_opened_at = ImGui::GetTime();
        ui_anim_request();
        ImGui::OpenPopup("About this song###SongAbout");

        if (is_yt)
        {
            const uint64_t epoch = ++g_epoch;
            const std::string id = g_pending.id;
            tasks::spawn([&state, id, epoch]() {
                const SongAboutData data = backend_song_about(id);
                SongAboutData snapshot;
                bool save_after_fast = false;
                bool fetch_extras = false;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (epoch != g_epoch)
                        return;
                    g_view.loading = false;
                    if (data.ok)
                    {
                        apply_fast_about(g_view, data);
                        g_view.failed = false;
                        g_view.error.clear();
                        if (!g_view.complete)
                            g_view.extras_loading = true;
                        fetch_extras = true;
                        snapshot = about_snapshot(g_view);
                        save_after_fast = true;
                    }
                    else if (!g_view.has_data)
                    {
                        g_view.failed = true;
                        g_view.error = data.error;
                        g_view.extras_loading = false;
                    }
                    else
                    {
                        // Cached copy stays visible; a failed background
                        // refresh must not replace it with an error card.
                        g_view.extras_loading = false;
                    }
                }
                if (save_after_fast)
                    save_about_cache(id, snapshot);
                state.repaint_requested = true;
                if (!fetch_extras)
                    return;

                // Likes and comments need the slow yt-dlp pass; fetch them
                // after the description is already on screen.
                const SongAboutData extra = backend_song_extras(id);
                SongAboutData completed;
                bool save_completed = false;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (epoch != g_epoch)
                        return;
                    g_view.extras_loading = false;
                    if (extra.ok)
                    {
                        apply_extra_about(g_view, extra);
                        completed = about_snapshot(g_view);
                        save_completed = true;
                    }
                }
                if (save_completed)
                    save_about_cache(id, completed);
                state.repaint_requested = true;
            });
        }
    }

    // Entrance/exit: fade + a short vertical slide. The exit keeps the popup
    // alive for 0.16 s so the card can leave gracefully.
    float anim = 1.0f;
    bool closing_done = false;
    if (g_closing && g_close_start >= 0.0)
    {
        const float t = (float)std::min(1.0, (ImGui::GetTime() - g_close_start) / 0.16);
        anim = 1.0f - t;
        closing_done = t >= 1.0f;
        if (!closing_done)
        {
            ui_anim_request();
            state.repaint_requested = true;
        }
    }
    else if (ui_animations_enabled() && g_opened_at >= 0.0)
    {
        const float t = (float)std::min(
            1.0, (ImGui::GetTime() - g_opened_at) / ui_anim_duration(0.18));
        anim = 1.0f - std::exp2(-10.0f * t);
        if (t < 1.0f)
            ui_anim_request();
    }

    const ImVec2 size(660.0f * ls, std::min(620.0f * ls, ImGui::GetIO().DisplaySize.y * 0.86f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Appearing);
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(ImVec2(center.x, center.y + (1.0f - anim) * 14.0f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radius_lg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_c().surface);
    ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg,
                          ImVec4(0.0f, 0.0f, 0.0f, 0.62f * anim));

    const bool open = ImGui::BeginPopupModal("About this song###SongAbout", nullptr,
                                             ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoTitleBar |
                                                 ImGuiWindowFlags_NoSavedSettings |
                                                 ImGuiWindowFlags_NoScrollbar |
                                                 ImGuiWindowFlags_NoScrollWithMouse);
    if (!open)
    {
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar(3);
        ImGui::End();
        return;
    }

    // Click anywhere outside the card to dismiss it. Keep it open while the
    // credit picker is up, since that popup sits outside this window.
    const bool clicked_outside =
        ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
        !ImGui::IsPopupOpen("##about_artist_pick");

    AboutView view;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        view = g_view;
    }

    if (!view.loading && g_body_start < 0.0)
        g_body_start = ImGui::GetTime();
    float body_t = 1.0f;
    if (ui_animations_enabled() && g_body_start >= 0.0)
    {
        const float bt = (float)std::min(
            1.0, (ImGui::GetTime() - g_body_start) / 1.10);
        body_t = 1.0f - std::exp2(-10.0f * bt);
        if (bt < 1.0f)
        {
            ui_anim_request();
            state.repaint_requested = true;
        }
    }

    const ImVec2 win_pos = ImGui::GetWindowPos();
    const ImVec2 win_size = ImGui::GetWindowSize();
    const ImVec2 win_max(win_pos.x + win_size.x, win_pos.y + win_size.y);
    ImDrawList *dl = ImGui::GetWindowDrawList();

    // Cover-blur backdrop, the same cached texture the hero card uses.
    if (ui_animations_enabled() && anim < 0.999f)
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim);
    if (!view.track.thumbnail_url.empty() && !power::low_power())
    {
        ui_hero_blur_request(view.track.thumbnail_url);
        const GLuint blur = ui_hero_blur_texture(view.track.thumbnail_url);
        int bw = 0, bh = 0;
        if (blur && ui_hero_blur_size(view.track.thumbnail_url, bw, bh))
        {
            const TextureInfo info{blur, bw, bh};
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            const ImVec2 box(win_size.x, win_size.y);
            if (!cover_uv(info, box.x, box.y, u0, v0, u1, v1))
            {
                u0 = v0 = 0.0f;
                u1 = v1 = 1.0f;
            }
            dl->AddImageRounded((ImTextureID)(intptr_t)blur, win_pos, win_max,
                                ImVec2(u0, v0), ImVec2(u1, v1),
                                IM_COL32(255, 255, 255, (int)(90.0f * anim)),
                                m.radius_lg);
        }
    }
    // Dark scrim so the copy stays legible over any artwork, plus a faint
    // accent wash from the top edge.
    dl->AddRectFilled(win_pos, win_max, IM_COL32(10, 10, 13, (int)(208.0f * anim)),
                      m.radius_lg);
    dl->AddRectFilledMultiColor(
        win_pos, ImVec2(win_max.x, win_pos.y + win_size.y * 0.55f),
        ui_accent_u32(0.24f * anim), ui_accent_u32(0.08f * anim), 0, 0);
    dl->AddLine(ImVec2(win_pos.x + m.radius_lg, win_pos.y + 1.0f),
                ImVec2(win_max.x - m.radius_lg, win_pos.y + 1.0f),
                ui_with_alpha(ui_accent_u32(1.0f), 0.55f * anim), 1.0f);

    const float pad = m.space_5;
    const float art = 150.0f * ls;
    const ImVec2 art_min(win_pos.x + pad, win_pos.y + pad);
    const ImVec2 art_max(art_min.x + art, art_min.y + art);

    // Soft accent glow behind the sleeve.
    dl->AddCircleFilled(ImVec2((art_min.x + art_max.x) * 0.5f, (art_min.y + art_max.y) * 0.5f),
                        art * 0.78f, ui_accent_u32(0.16f * anim), 48);
    draw_cover(dl, view.track.thumbnail_url, art_min, art_max, m.radius_md, anim);

    // The sleeve opens the album.
    ImGui::SetCursorScreenPos(art_min);
    ImGui::InvisibleButton("##about_cover_hit", ImVec2(art, art));
    const bool cover_click = ImGui::IsItemClicked();
    if (ImGui::IsItemHovered())
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Open album");
    }

    const float text_x = art_max.x + m.space_5;
    const float text_w = std::max(120.0f, win_max.x - pad - text_x);

    float ty = win_pos.y + pad + 2.0f * ls;
    const std::string title = view.track.title.empty() ? "Unknown Title" : view.track.title;
    ui_push_medium(30.0f);
    ImGui::SetCursorScreenPos(ImVec2(text_x, ty));
    ImGui::InvisibleButton("##about_title_hit", ImVec2(text_w, 34.0f * m.text_scale));
    const bool title_click = ImGui::IsItemClicked();
    if (ImGui::IsItemHovered())
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Open album");
    }
    ImGui::SetCursorScreenPos(ImVec2(text_x, ty));
    const std::string title_draw = ui_ellipsize(g_ui_fonts.medium, 30.0f, title, text_w);
    ImGui::TextColored(ui_c().text, "%s", title_draw.c_str());
    if (ImGui::IsItemHovered() && title_draw != title)
        ImGui::SetTooltip("%s", title.c_str());
    ImGui::PopFont();
    ty = ImGui::GetItemRectMax().y + m.space_2;

    ui_push_medium(20.0f);
    ImGui::SetCursorScreenPos(ImVec2(text_x, ty));
    ImGui::InvisibleButton("##about_artist_hit", ImVec2(text_w, 22.0f * m.text_scale));
    const bool artist_click = ImGui::IsItemClicked();
    if (ImGui::IsItemHovered())
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Open artist");
    }
    ImGui::SetCursorScreenPos(ImVec2(text_x, ty));
    ImGui::TextColored(ui_c().text_muted, "%s", view.track.artist.c_str());
    ImGui::PopFont();
    ty = ImGui::GetItemRectMax().y + m.space_2;

    const std::vector<std::string> header_names = split_artist_names(view.track.artist);
    if (artist_click)
    {
        if (header_names.size() > 1)
            ImGui::OpenPopup("##about_artist_pick");
        else
        {
            Track t = view.track;
            close_dialog();
            if (state.lyrics_immersive)
                state.lyrics_immersive = false;
            open_artist_from_track(state, t);
        }
    }
    if (cover_click || title_click)
    {
        Track t = view.track;
        close_dialog();
        if (state.lyrics_immersive)
            state.lyrics_immersive = false;
        open_album_from_track(state, t);
    }

    // Stats line: views Â· likes Â· published Â· category.
    std::string stats;
    auto count_up = [&](const std::string &raw) {
        const long long v = std::atoll(raw.c_str());
        if (v <= 0)
            return std::string();
        return format_count(std::to_string((long long)((double)v * (double)body_t)));
    };
    const std::string views = count_up(view.view_count);
    if (!views.empty())
        stats = views + " views";
    std::string uploaded = view.publish_date;
    if (uploaded.empty() && view.upload_date.size() == 8)
        uploaded = view.upload_date.substr(0, 4) + "-" + view.upload_date.substr(4, 2) +
                   "-" + view.upload_date.substr(6, 2);
    bool likes_animating = false;
    const std::string likes = likes_text(view.likes, g_like_anim, likes_animating);
    if (likes_animating)
    {
        ui_anim_request();
        state.repaint_requested = true;
    }
    if (!likes.empty())
    {
        if (!stats.empty())
            stats += "  Â·  ";
        stats += likes + " likes";
    }
    if (!uploaded.empty())
    {
        if (!stats.empty())
            stats += "  Â·  ";
        stats += "Uploaded " + uploaded;
    }
    if (!view.category.empty())
    {
        if (!stats.empty())
            stats += "  Â·  ";
        stats += view.category;
    }
    if (!view.track.album.empty())
    {
        if (!stats.empty())
            stats += "  Â·  ";
        stats += view.track.album;
    }
    ui_push_small();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, body_t * anim);
    ImGui::SetCursorScreenPos(ImVec2(text_x, ty + (1.0f - body_t) * 6.0f));
    ImGui::PushTextWrapPos(text_x + text_w);
    ImGui::TextColored(ui_c().text_dim, "%s", stats.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleVar();
    ImGui::PopFont();
    ty = ImGui::GetItemRectMax().y + m.space_3;

    // The fetch status lives in the header gap between the stats and the body.
    // That keeps it on screen without scrolling and, because its row is always
    // reserved, it never pushes the About copy down when it appears.
    if (!view.loading && !view.description.empty() && g_desc_start < 0.0)
        g_desc_start = ImGui::GetTime();
    bool desc_typing = false;
    if (!view.description.empty() && g_desc_start >= 0.0)
    {
        const double dur =
            std::max(0.45, std::min(3.5, (double)view.description.size() / 120.0));
        desc_typing = (ImGui::GetTime() - g_desc_start) < dur;
    }
    const float status_h = 22.0f * ls;
    // Only start once the fast metadata pass has landed: before that
    // `body_t` is still 1.0 (its clock starts when loading flips) and the
    // line would type, get hidden by the description typing, then reappear
    // fully typed. `!view.failed` keeps it off the error card.
    if (view.extras_loading && !view.loading && !view.failed && !desc_typing &&
        body_t >= 0.999f)
    {
        ImGui::SetCursorScreenPos(ImVec2(text_x, ty + 2.0f * ls));
        draw_loading_status_line("Loading comments and likes", g_typing_start,
                                 0.95f * anim, &state);
    }

    // Local files have no YouTube metadata; say so instead of an empty panel.
    const float body_top = std::max(art_max.y, ty + status_h) + m.space_4;
    const float body_bottom = win_max.y - 78.0f * ls;
    ImGui::SetCursorScreenPos(ImVec2(win_pos.x + pad, body_top));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##song_about_body", ImVec2(win_size.x - pad * 2.0f,
                                                 std::max(80.0f * ls, body_bottom - body_top)),
                      ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, body_t * anim);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (1.0f - body_t) * 8.0f);
    if (view.local)
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted,
                           "This is a local file, so there are no YouTube stats for it.");
        ImGui::PopFont();
    }
    else if (view.loading)
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "Reading the sleeve notes...");
        ImGui::PopFont();
    }
    else if (view.failed)
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "%s",
                           view.error.empty() ? "Couldn't load song details."
                                              : view.error.c_str());
        ImGui::PopFont();
    }
    else
    {
        if (!view.description.empty())
        {
            ui_section_header("About");
            if (g_desc_start < 0.0)
                g_desc_start = ImGui::GetTime();
            const std::string &full = view.description;
            const double dur =
                std::max(0.45, std::min(3.5, (double)full.size() / 120.0));
            const float dt = (float)std::min(
                1.0, (ImGui::GetTime() - g_desc_start) / dur);
            size_t n = (size_t)((double)full.size() * dt);
            while (n < full.size() && ((unsigned char)full[n] & 0xC0) == 0x80)
                ++n;
            std::string shown = full.substr(0, n);
            const bool typing = dt < 1.0f;
            if (typing)
            {
                shown += "\xE2\x96\x8C"; // caret
                ui_anim_request();
                state.repaint_requested = true;
            }
            ui_push_small();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                                   ImGui::GetContentRegionAvail().x);
            ImGui::TextColored(ui_c().text_muted, "%s", shown.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
        }
        else
        {
            ui_push_small();
            ImGui::TextColored(ui_c().text_muted, "No description for this track.");
            ImGui::PopFont();
        }

        // Clickable links from the description, once the copy has typed in.
        if (!desc_typing && !view.description.empty())
            ui_draw_text_links(view.description);
        if (!view.comments.empty())
        {
            ImGui::Dummy(ImVec2(0.0f, m.space_4));
            if (view.comments.size() != g_seen_comments)
            {
                g_seen_comments = view.comments.size();
                g_comments_start = ImGui::GetTime();
            }
            float ca = 1.0f;
            if (ui_animations_enabled() && g_comments_start >= 0.0)
            {
                const float ct = (float)std::min(
                    1.0, (ImGui::GetTime() - g_comments_start) / 0.40);
                ca = 1.0f - std::exp2(-10.0f * ct);
                if (ct < 1.0f)
                {
                    ui_anim_request();
                    state.repaint_requested = true;
                }
            }
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ca * anim);
            ui_section_header("Comments", nullptr);

            std::vector<const SongComment *> tops;
            std::map<std::string, std::vector<const SongComment *>> replies;
            for (const SongComment &c : view.comments)
            {
                if (c.parent.empty() || c.parent == "root")
                    tops.push_back(&c);
                else
                    replies[c.parent].push_back(&c);
            }
            static std::map<std::string, int> s_reply_shown;
            static uint64_t s_reply_epoch = 0;
            if (s_reply_epoch != g_epoch)
            {
                s_reply_epoch = g_epoch;
                s_reply_shown.clear();
            }
            const float av = 30.0f * ls;
            int uid = 0;
            auto draw_comment = [&](const SongComment &c, bool reply) {
                const int ci = uid++;
                ImGui::PushID(ci);
                float caa = ca * anim;
                if (ui_animations_enabled() && g_comments_start >= 0.0)
                {
                    const float ct = (float)std::min(
                        1.0, (ImGui::GetTime() - g_comments_start - 0.06 * ci) / 0.42);
                    const float cl = std::max(0.0f, ct);
                    caa = ca * anim * (1.0f - std::exp2(-10.0f * cl));
                    const float u = cl - 1.0f;
                    const float back = 1.0f + 2.2f * u * u * u + 1.2f * u * u;
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, caa);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                                         (1.0f - back) * 9.0f);
                    if (cl < 1.0f)
                    {
                        ui_anim_request();
                        state.repaint_requested = true;
                    }
                }
                else
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, caa);
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (reply ? 30.0f * ls : 0.0f));
                const float cav = reply ? av * 0.72f : av;
                const ImVec2 cp = ImGui::GetCursorScreenPos();
                draw_cover(ImGui::GetWindowDrawList(), c.avatar, cp,
                           ImVec2(cp.x + cav, cp.y + cav), cav * 0.5f, caa);
                ImGui::Dummy(ImVec2(cav, cav));
                ImGui::SameLine(0.0f, m.space_2);
                ImGui::BeginGroup();
                ui_push_small();
                ImGui::TextColored(ui_c().text, "%s",
                                   c.author.empty() ? "YouTube listener" : c.author.c_str());
                ImGui::PopFont();
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                                       ImGui::GetContentRegionAvail().x);
                ImGui::TextColored(ui_c().text_muted, "%s", c.text.c_str());
                ImGui::PopTextWrapPos();
                std::string meta = c.when;
                if (!c.likes.empty() && c.likes != "0")
                    meta += (meta.empty() ? "" : "  Â·  ") + c.likes + " likes";
                if (!meta.empty())
                {
                    ui_push_small();
                    ImGui::TextColored(ui_c().text_dim, "%s", meta.c_str());
                    ImGui::PopFont();
                }
                ImGui::EndGroup();
                ImGui::Dummy(ImVec2(0.0f, m.space_2));
                ImGui::PopStyleVar();
                ImGui::PopID();
            };

            const int shown = std::min(view.visible_comments, (int)tops.size());
            for (int i = 0; i < shown; ++i)
            {
                const SongComment &c = *tops[i];
                draw_comment(c, false);
                auto it = replies.find(c.id);
                if (it == replies.end())
                    continue;
                int &rv = s_reply_shown[c.id];
                if (rv == 0)
                    rv = 2;
                const int rn = std::min(rv, (int)it->second.size());
                for (int r = 0; r < rn; ++r)
                    draw_comment(*it->second[r], true);
                if (rn < (int)it->second.size())
                {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 30.0f * ls);
                    ImGui::PushID(90000 + i);
                    if (ui_pill_button("replies_more", "Show more replies",
                                       UiIcon::ChevronDown,
                                       ImGui::GetCursorScreenPos(),
                                       ImVec2(0.0f, m.control_h * 0.82f), false, 1.0f,
                                       true))
                    {
                        rv += 3;
                        state.repaint_requested = true;
                    }
                    ImGui::PopID();
                }
            }
            if (shown < (int)tops.size() &&
                ImGui::GetScrollY() + ImGui::GetWindowHeight() >=
                    ImGui::GetScrollMaxY() - 24.0f)
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_view.visible_comments = std::min((int)tops.size(), shown + 5);
                state.repaint_requested = true;
            }
            ImGui::PopStyleVar();
        }
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::PopStyleColor();

    // Footer actions, using the same pill buttons as the artist page.
    const float bh = m.control_h;
    ImGui::SetCursorScreenPos(
        ImVec2(win_pos.x + pad, win_max.y - bh - m.space_4));
    if (!view.track.id.empty() || !view.track.artist_id.empty())
    {
        if (ui_pill_button("about_artist_btn", "View artist", UiIcon::Artist,
                           ImGui::GetCursorScreenPos(), ImVec2(0.0f, bh), false, 1.0f,
                           true))
        {
            Track t = view.track;
            const std::vector<std::string> names = split_artist_names(t.artist);
            if (names.size() > 1)
            {
                // Stay in the dialog and let the user pick the credit.
                ImGui::OpenPopup("##about_artist_pick");
            }
            else
            {
                close_dialog();
                if (state.lyrics_immersive)
                    state.lyrics_immersive = false;
                open_artist_from_track(state, t);
            }
        }
        ImGui::SameLine(0.0f, m.space_2);
    }
    if (!view.track.album_id.empty() || !view.track.album.empty())
    {
        if (ui_pill_button("about_album_btn", "View album", UiIcon::Album,
                           ImGui::GetCursorScreenPos(), ImVec2(0.0f, bh), false, 1.0f,
                           true))
        {
            Track t = view.track;
            close_dialog();
            if (state.lyrics_immersive)
                state.lyrics_immersive = false;
            open_album_from_track(state, t);
        }
        ImGui::SameLine(0.0f, m.space_2);
    }
    if (view.track.id.size() == 11)
    {
        if (ui_pill_button("about_yt_btn", "YouTube", UiIcon::Expand,
                           ImGui::GetCursorScreenPos(), ImVec2(0.0f, bh), false, 1.0f,
                           true))
            ui_open_external_url("https://www.youtube.com/watch?v=" + view.track.id);
        ImGui::SameLine(0.0f, m.space_2);
    }
    if (ui_pill_button("about_done_btn", "Done", UiIcon::Check,
                       ImGui::GetCursorScreenPos(), ImVec2(100.0f * ls, bh), true, 1.0f,
                       true))
        close_dialog();

    ui_artist_picker_popup(state, "##about_artist_pick",
                           split_artist_names(view.track.artist),
                           view.track.artist_id);

    if (ImGui::IsKeyPressed(ImGuiKey_Escape) || clicked_outside)
        close_dialog();
    if (closing_done)
        finish_close();

    if (ui_animations_enabled() && anim < 0.999f)
        ImGui::PopStyleVar(); // alpha

    ImGui::EndPopup();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(3);
    ImGui::End();
}

void ui_song_about_inline(AppState &state, const Track &track, float width,
                          float height)
{
    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;
    const float w = std::max(1.0f, width);
    const float h = std::max(80.0f, height);

    bool start = false;
    bool track_changed = false;
    uint64_t epoch = 0;
    AboutView view;
    {
        std::lock_guard<std::mutex> lock(g_inline_mutex);
        if (g_inline_view.track.id != track.id)
        {
            track_changed = true;
            const bool is_yt =
                track.id.rfind("local:", 0) != 0 && track.id.size() == 11;
            SongAboutData cached;
            const bool had_cache =
                is_yt && load_about_cache(track.id, cached) && cached.ok;
            g_inline_view = AboutView{};
            g_inline_view.track = track;
            g_inline_view.local = track.id.rfind("local:", 0) == 0;
            g_inline_view.visible_comments = 5;
            if (had_cache)
            {
                apply_cached_about(g_inline_view, cached);
                g_inline_view.loading = false;
                g_inline_view.extras_loading = !cached.complete;
            }
            else
            {
                g_inline_view.loading = is_yt;
                g_inline_view.extras_loading = is_yt;
            }
            g_inline_body_start = -1.0;
            g_inline_desc_start = -1.0;
            g_inline_comments_start = -1.0;
            g_inline_typing_start = -1.0;
            g_inline_seen_comments = 0;
            epoch = ++g_inline_epoch;
            start = is_yt;
        }
        view = g_inline_view;
    }
    if (track_changed)
        g_inline_like_anim = LikeCountAnim{};

    if (start)
    {
        const std::string id = track.id;
        tasks::spawn([&state, id, epoch]() {
            const SongAboutData data = backend_song_about(id);
            SongAboutData snapshot;
            bool save_after_fast = false;
            bool fetch_extras = false;
            {
                std::lock_guard<std::mutex> lock(g_inline_mutex);
                if (epoch != g_inline_epoch)
                    return;
                g_inline_view.loading = false;
                if (data.ok)
                {
                    apply_fast_about(g_inline_view, data);
                    g_inline_view.failed = false;
                    g_inline_view.error.clear();
                    if (!g_inline_view.complete)
                        g_inline_view.extras_loading = true;
                    fetch_extras = true;
                    snapshot = about_snapshot(g_inline_view);
                    save_after_fast = true;
                }
                else if (!g_inline_view.has_data)
                {
                    g_inline_view.failed = true;
                    g_inline_view.error = data.error;
                    g_inline_view.extras_loading = false;
                }
                else
                {
                    g_inline_view.extras_loading = false;
                }
            }
            if (save_after_fast)
                save_about_cache(id, snapshot);
            state.repaint_requested = true;
            if (!fetch_extras)
                return;

            const SongAboutData extra = backend_song_extras(id);
            SongAboutData completed;
            bool save_completed = false;
            {
                std::lock_guard<std::mutex> lock(g_inline_mutex);
                if (epoch != g_inline_epoch)
                    return;
                g_inline_view.extras_loading = false;
                if (extra.ok)
                {
                    apply_extra_about(g_inline_view, extra);
                    completed = about_snapshot(g_inline_view);
                    save_completed = true;
                }
            }
            if (save_completed)
                save_about_cache(id, completed);
            state.repaint_requested = true;
        });
    }

    if (g_inline_body_start < 0.0 && !view.loading)
        g_inline_body_start = ImGui::GetTime();
    float body_t = 1.0f;
    if (ui_animations_enabled() && g_inline_body_start >= 0.0)
    {
        const float bt = (float)std::min(
            1.0, (ImGui::GetTime() - g_inline_body_start) / 1.10);
        body_t = 1.0f - std::exp2(-10.0f * bt);
        if (bt < 1.0f)
        {
            ui_anim_request();
            state.repaint_requested = true;
        }
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, body_t);
    ImGui::BeginChild("##SongAboutInline", ImVec2(w, h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar);
    smooth_scroll_child();
    const float inner_w = std::max(1.0f, ImGui::GetContentRegionAvail().x);

    if (view.local)
    {
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w);
        ImGui::TextColored(ui_c().text_muted,
                           "This is a local file, so there are no YouTube stats for it.");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    else if (view.loading)
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "Reading the sleeve notes...");
        ImGui::PopFont();
    }
    else if (view.failed)
    {
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w);
        ImGui::TextColored(ui_c().text_muted, "%s",
                           view.error.empty() ? "Couldn't load song details."
                                              : view.error.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    else
    {
        auto dim_col = [](const ImVec4 &c, float a) {
            ImVec4 o = c;
            o.w *= a;
            return o;
        };
        std::string stats1;
        auto count_up = [&](const std::string &raw) {
            const long long v = std::atoll(raw.c_str());
            if (v <= 0)
                return std::string();
            return format_count(std::to_string((long long)((double)v * (double)body_t)));
        };
        const std::string views = count_up(view.view_count);
        if (!views.empty())
            stats1 = views + " views";
        std::string uploaded = view.publish_date;
        if (uploaded.empty() && view.upload_date.size() == 8)
            uploaded = view.upload_date.substr(0, 4) + "-" +
                       view.upload_date.substr(4, 2) + "-" +
                       view.upload_date.substr(6, 2);
        bool likes_animating = false;
        const std::string likes =
            likes_text(view.likes, g_inline_like_anim, likes_animating);
        if (likes_animating)
        {
            ui_anim_request();
            state.repaint_requested = true;
        }
        if (!likes.empty())
            stats1 += (stats1.empty() ? "" : "  \xC2\xB7  ") + likes + " likes";
        if (!stats1.empty())
        {
            ui_push_small();
            ImGui::TextColored(dim_col(ui_c().text_dim, 0.95f), "%s",
                               stats1.c_str());
            ImGui::PopFont();
        }
        if (!uploaded.empty())
        {
            ui_push_small();
            ImGui::TextColored(dim_col(ui_c().text_dim, 0.72f),
                               "Uploaded %s", uploaded.c_str());
            ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0.0f, m.space_2));

        // Reserved status row above About. It holds the animated likes-and-
        // comments loader while the slow extras pass runs, then stays as an
        // equal-height empty slot so the About block never jumps upward.
        const float status_fs = 20.0f * m.text_scale;
        const float status_h = std::max(
            22.0f * ls,
            g_ui_fonts.body->CalcTextSizeA(status_fs, FLT_MAX, 0.0f, "Ag").y);
        draw_loading_status_slot("Loading comments and likes", g_inline_typing_start,
                                 status_h, view.extras_loading && !view.failed,
                                 &state);

        const std::string clean_desc = clean_about_description(view.description);
        if (!clean_desc.empty())
        {
            const float lab_fs = 12.5f * m.text_scale;
            const ImVec2 lp = ImGui::GetCursorScreenPos();
            const ImVec2 lsz = g_ui_fonts.medium->CalcTextSizeA(
                lab_fs, FLT_MAX, 0.0f, "DESCRIPTION");
            ImDrawList *ddl = ImGui::GetWindowDrawList();
            ddl->AddText(g_ui_fonts.medium, lab_fs,
                         ImVec2(lp.x, lp.y + 2.0f * ls),
                         ui_with_alpha(ui_text_dim_u32(), 0.82f), "DESCRIPTION");
            ImGui::Dummy(ImVec2(inner_w, lsz.y + 8.0f * ls));
            draw_about_description_text(clean_desc, inner_w);
        }
        else
        {
            ui_push_small();
            ImGui::TextColored(dim_col(ui_c().text_dim, 0.80f),
                               "No description for this track.");
            ImGui::PopFont();
        }

        if (!view.comments.empty())
        {
            std::vector<const SongComment *> tops;
            std::map<std::string, std::vector<const SongComment *>> replies;
            for (const SongComment &c : view.comments)
            {
                if (c.parent.empty() || c.parent == "root")
                    tops.push_back(&c);
                else
                    replies[c.parent].push_back(&c);
            }
            if (!tops.empty())
            {
                ImGui::Dummy(ImVec2(0.0f, m.space_3));
                if (view.comments.size() != g_inline_seen_comments)
                {
                    g_inline_seen_comments = view.comments.size();
                    g_inline_comments_start = ImGui::GetTime();
                }
                float ca = 1.0f;
                if (ui_animations_enabled() && g_inline_comments_start >= 0.0)
                {
                    const float ct = (float)std::min(
                        1.0, (ImGui::GetTime() - g_inline_comments_start) / 0.40);
                    ca = 1.0f - std::exp2(-10.0f * ct);
                    if (ct < 1.0f)
                    {
                        ui_anim_request();
                        state.repaint_requested = true;
                    }
                }
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ca);
                const std::string cmeta = std::to_string(view.comments.size()) +
                                          (view.comments.size() == 1 ? " comment" : " comments");
                ui_section_header("Comments", cmeta.c_str());

                static std::map<std::string, int> s_reply_shown;
                static uint64_t s_reply_epoch = 0;
                if (s_reply_epoch != g_inline_epoch)
                {
                    s_reply_epoch = g_inline_epoch;
                    s_reply_shown.clear();
                }
                const float av = 26.0f * ls;
                int uid = 0;
                auto draw_comment = [&](const SongComment &c, bool reply) {
                    const int ci = uid++;
                    ImGui::PushID(80000 + ci);
                    float caa = ca;
                    if (ui_animations_enabled() && g_inline_comments_start >= 0.0)
                    {
                        const float ct = (float)std::min(
                            1.0, (ImGui::GetTime() - g_inline_comments_start - 0.06 * ci) / 0.42);
                        const float cl = std::max(0.0f, ct);
                        caa = ca * (1.0f - std::exp2(-10.0f * cl));
                        const float u = cl - 1.0f;
                        const float back = 1.0f + 2.2f * u * u * u + 1.2f * u * u;
                        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, caa);
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                                             (1.0f - back) * 9.0f);
                        if (cl < 1.0f)
                        {
                            ui_anim_request();
                            state.repaint_requested = true;
                        }
                    }
                    else
                        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, caa);
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (reply ? 28.0f * ls : 0.0f));
                    const float cav = reply ? av * 0.74f : av;
                    const ImVec2 cp = ImGui::GetCursorScreenPos();
                    draw_cover(ImGui::GetWindowDrawList(), c.avatar, cp,
                               ImVec2(cp.x + cav, cp.y + cav), cav * 0.5f, 1.0f);
                    ImGui::Dummy(ImVec2(cav, cav));
                    ImGui::SameLine(0.0f, m.space_2);
                    ImGui::BeginGroup();
                    ui_push_small();
                    ImGui::TextColored(ui_c().text, "%s",
                                       c.author.empty() ? "YouTube listener" : c.author.c_str());
                    ImGui::PopFont();
                    const float wrap_w = std::max(
                        60.0f, ImGui::GetContentRegionAvail().x + (reply ? 28.0f * ls : 0.0f));
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w);
                    ImGui::TextColored(ui_c().text_muted, "%s", c.text.c_str());
                    ImGui::PopTextWrapPos();
                    std::string meta = c.when;
                    if (!c.likes.empty() && c.likes != "0")
                        meta += (meta.empty() ? "" : "  \xC2\xB7  ") + c.likes + " likes";
                    if (!meta.empty())
                    {
                        ui_push_small();
                        ImGui::TextColored(ui_c().text_dim, "%s", meta.c_str());
                        ImGui::PopFont();
                    }
                    ImGui::EndGroup();
                    ImGui::Dummy(ImVec2(0.0f, m.space_2));
                    ImGui::PopStyleVar();
                    ImGui::PopID();
                };

                const int shown = std::min(view.visible_comments, (int)tops.size());
                for (int i = 0; i < shown; ++i)
                {
                    const SongComment &c = *tops[(size_t)i];
                    draw_comment(c, false);
                    auto it = replies.find(c.id);
                    if (it == replies.end())
                        continue;
                    int &rv = s_reply_shown[c.id];
                    if (rv == 0)
                        rv = 2;
                    const int rn = std::min(rv, (int)it->second.size());
                    for (int r = 0; r < rn; ++r)
                        draw_comment(*it->second[(size_t)r], true);
                    if (rn < (int)it->second.size())
                    {
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28.0f * ls);
                        ImGui::PushID(90000 + i);
                        if (ui_pill_button("replies_more", "Show more replies",
                                           UiIcon::ChevronDown,
                                           ImGui::GetCursorScreenPos(),
                                           ImVec2(0.0f, m.control_h * 0.82f), false, 1.0f,
                                           true))
                        {
                            rv += 3;
                            state.repaint_requested = true;
                        }
                        ImGui::PopID();
                    }
                }
                if (shown < (int)tops.size() &&
                    ImGui::GetScrollY() + ImGui::GetWindowHeight() >=
                        ImGui::GetScrollMaxY() - 24.0f)
                {
                    std::lock_guard<std::mutex> lock(g_inline_mutex);
                    g_inline_view.visible_comments = std::min((int)tops.size(), shown + 5);
                    state.repaint_requested = true;
                }
                ImGui::PopStyleVar();
            }
        }
    }

    // Give the last row room above the bottom edge fade.
    ImGui::Dummy(ImVec2(0.0f, 34.0f * ls));
    {
        ImDrawList *fdl = ImGui::GetWindowDrawList();
        const ImVec2 clip_min = fdl->GetClipRectMin();
        const ImVec2 clip_max = fdl->GetClipRectMax();
        const float max_scroll = ImGui::GetScrollMaxY();
        const float scroll = ImGui::GetScrollY();
        const float fade_h = 36.0f * ls;
        if (max_scroll > 1.0f && clip_max.y - clip_min.y > fade_h * 2.0f)
        {
            auto bg_at = [&](float y) {
                ImVec4 c = ui_backdrop_sample(
                    ImVec2((clip_min.x + clip_max.x) * 0.5f, y));
                const float scrim = (ui_theme_is_light() ? 6.0f : 34.0f) / 255.0f;
                c.x *= 1.0f - scrim;
                c.y *= 1.0f - scrim;
                c.z *= 1.0f - scrim;
                c.w = 1.0f;
                return c;
            };
            const ImVec4 top_bg = bg_at(clip_min.y);
            const ImVec4 bot_bg = bg_at(clip_max.y);
            const ImU32 top_solid = ui_with_alpha(ui_col(top_bg), 0.96f);
            const ImU32 top_clear = ui_with_alpha(ui_col(top_bg), 0.0f);
            const ImU32 bot_solid = ui_with_alpha(ui_col(bot_bg), 0.96f);
            const ImU32 bot_clear = ui_with_alpha(ui_col(bot_bg), 0.0f);
            if (scroll > 1.0f)
                fdl->AddRectFilledMultiColor(
                    clip_min, ImVec2(clip_max.x, clip_min.y + fade_h),
                    top_solid, top_solid, top_clear, top_clear);
            fdl->AddRectFilledMultiColor(
                ImVec2(clip_min.x, clip_max.y - fade_h), clip_max,
                bot_clear, bot_clear, bot_solid, bot_solid);
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
}
