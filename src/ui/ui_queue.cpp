#include "ui.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_layout.h"
#include "ui_notify.h"
#include "ui_theme.h"
#include "mpvplayer.h"
#include "tasks.h"
#include "ytdlp.h"
#include "writeback.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{

std::string fmt_queue_clock(int secs)
{
    if (secs < 0)
        secs = 0;
    const int h = secs / 3600;
    const int m = (secs / 60) % 60;
    const int s = secs % 60;
    char buf[32];
    if (h > 0)
        std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, s);
    else
        std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    return buf;
}

std::string fmt_queue_total(int secs)
{
    if (secs <= 0)
        return "";
    const int h = secs / 3600;
    const int m = (secs / 60) % 60;
    const int s = secs % 60;
    char buf[32];
    if (h > 0)
    {
        if (m > 0)
            std::snprintf(buf, sizeof(buf), "%dh %dm", h, m);
        else
            std::snprintf(buf, sizeof(buf), "%dh", h);
    }
    else if (m > 0)
        std::snprintf(buf, sizeof(buf), "%dm", m);
    else
        std::snprintf(buf, sizeof(buf), "%ds", s);
    return buf;
}

std::string trim_copy(std::string s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.erase(0, 1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    return s;
}

bool is_bare_video_id(const std::string &s)
{
    if (s.size() != 11)
        return false;
    for (unsigned char c : s)
    {
        if (!(std::isalnum(c) || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool is_unresolved_raw_track(const Track &t)
{
    if (t.id.empty() || t.id.rfind("local:", 0) == 0)
        return false;
    if (!is_bare_video_id(t.title))
        return false;
    const bool unknown_artist = t.artist.empty() || t.artist == "Unknown" ||
                                t.artist == "Unknown Artist";
    return unknown_artist && t.duration_sec <= 0;
}

// Background-resolved metadata for queue rows that arrived as bare YouTube
// IDs. Workers only touch the static map under the mutex; the UI thread folds
// resolved rows into state.play_queue on its own threads.
std::mutex g_queue_meta_mutex;
std::unordered_map<std::string, Track> g_queue_resolved_meta;
std::unordered_set<std::string> g_queue_meta_requested;

void resolve_queue_metadata(AppState &state)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_queue_meta_mutex);
        for (Track &t : state.play_queue)
        {
            if (!is_unresolved_raw_track(t))
                continue;
            auto it = g_queue_resolved_meta.find(t.id);
            if (it == g_queue_resolved_meta.end())
                continue;
            const Track &m = it->second;
            if (!m.title.empty())
                t.title = m.title;
            if (!m.artist.empty())
                t.artist = m.artist;
            if (!m.album.empty())
                t.album = m.album;
            if (!m.album_id.empty())
                t.album_id = m.album_id;
            if (!m.artist_id.empty())
                t.artist_id = m.artist_id;
            if (!m.thumbnail_url.empty())
                t.thumbnail_url = m.thumbnail_url;
            if (m.duration_sec > 0)
                t.duration_sec = m.duration_sec;
            if (!m.url.empty())
                t.url = m.url;
            changed = true;
        }
    }
    if (changed)
    {
        state.queue_dirty = true;
        state.repaint_requested = true;
    }

    for (const Track &t : state.play_queue)
    {
        if (!is_unresolved_raw_track(t))
            continue;
        bool spawn = false;
        {
            std::lock_guard<std::mutex> lock(g_queue_meta_mutex);
            spawn = g_queue_meta_requested.insert(t.id).second;
        }
        if (!spawn)
            continue;
        const std::string id = t.id;
        tasks::spawn("queue-meta", [&state, id]() {
            Track fetched;
            std::string error;
            const bool ok = fetch_track_meta(id, fetched, error);
            if (ok)
            {
                std::lock_guard<std::mutex> lock(g_queue_meta_mutex);
                g_queue_resolved_meta[id] = fetched;
            }
            state.repaint_requested = true;
        });
    }
}

float queue_album_density(const std::vector<Track> &items)
{
    if (items.empty())
        return 0.0f;
    int with_album = 0;
    for (const Track &t : items)
    {
        if (!t.album.empty())
            ++with_album;
    }
    return (float)with_album / (float)items.size();
}

float queue_source_density(const std::vector<Track> &items)
{
    if (items.empty())
        return 0.0f;
    int with_source = 0;
    for (const Track &t : items)
    {
        if (t.from_party || t.is_video)
            ++with_source;
    }
    return (float)with_source / (float)items.size();
}

float queue_pill_width(const char *label, float height, const UiMetrics &m)
{
    const float text_w =
        (label && label[0])
            ? g_ui_fonts.medium->CalcTextSizeA(16.0f * m.text_scale, FLT_MAX, 0.0f, label).x
            : 0.0f;
    return 15.0f * m.layout_scale +
           (text_w > 0.0f ? 8.0f * m.layout_scale + text_w : 0.0f) +
           height * 0.9f;
}

float queue_icon_thickness(float icon_size)
{
    return std::clamp(icon_size * 0.096f, 1.3f, 2.0f);
}

struct QueueLayout
{
    bool compact = false;
    bool context_is_source = false;
    float full_w = 0.0f;
    float row_pad_x = 0.0f;
    float rank_w = 0.0f;
    float art = 0.0f;
    float text_gap = 0.0f;
    float title_base = 0.0f;
    float meta_base = 0.0f;
    float title_line = 0.0f;
    float meta_line = 0.0f;
    float inner_gap = 0.0f;
    float row_h = 0.0f;
    float pitch = 0.0f;
    float more_w = 0.0f;
    float action_btn = 0.0f;
    float action_gap = 0.0f;
    float actions_w = 0.0f;
    float dur_w = 0.0f;
    float context_w = 0.0f;
    float more_x = 0.0f;
    float dur_right = 0.0f;
    float dur_x = 0.0f;
    float context_left = 0.0f;
    float context_right = 0.0f;
    float actions_left = 0.0f;
    float actions_right = 0.0f;
    float index_x = 0.0f;
    float art_x = 0.0f;
    float text_x = 0.0f;
    float text_w = 1.0f;
};

QueueLayout compute_queue_layout(float full_w, bool compact, const UiMetrics &m,
                                 bool show_context = true,
                                 bool context_is_source = false)
{
    QueueLayout q;
    q.compact = compact;
    q.context_is_source = context_is_source;
    q.full_w = std::max(1.0f, full_w);
    q.row_pad_x = (compact ? 8.0f : 10.0f) * m.layout_scale;
    q.rank_w = compact ? 0.0f : 28.0f * m.layout_scale;
    q.art = compact ? ui_elem("list_thumb", 38.0f) : ui_elem("list_thumb", 44.0f);
    q.text_gap = compact ? m.space_2 : m.space_3;
    q.title_base = (compact ? 20.0f : 22.0f) * ui_elem_mult("list_title");
    q.meta_base = (compact ? 15.0f : 16.5f) * ui_elem_mult("list_meta");
    q.title_line = q.title_base * m.text_scale * 1.22f;
    q.meta_line = q.meta_base * m.text_scale * 1.24f;
    q.inner_gap = m.space_1;
    const float pad_y = ui_elem("list_row", compact ? 5.0f : 7.0f);
    q.row_h = std::max(q.art, q.title_line + q.inner_gap + q.meta_line) + pad_y * 2.0f;
    q.pitch = q.row_h + m.row_gap;
    q.more_w = (compact ? 30.0f : 32.0f) * m.layout_scale;
    q.action_btn = (compact ? 28.0f : 30.0f) * m.layout_scale;
    q.action_gap = 2.0f * m.layout_scale;
    q.actions_w = q.action_btn * 3.0f + q.action_gap * 2.0f;
    q.dur_w = (compact ? 46.0f : 56.0f) * m.layout_scale;
    q.context_w = (show_context && !compact &&
                   q.full_w >= 620.0f * m.layout_scale)
                      ? std::clamp(q.full_w * 0.19f, 140.0f * m.layout_scale,
                                   240.0f * m.layout_scale)
                      : 0.0f;
    q.more_x = q.full_w - q.row_pad_x - q.more_w;
    q.dur_right = q.more_x - m.space_2;
    q.dur_x = q.dur_right - q.dur_w;
    q.context_right = q.dur_x - m.space_3;
    q.context_left = q.context_w > 0.0f ? q.context_right - q.context_w : q.context_right;
    q.actions_right = q.context_w > 0.0f ? q.context_right : q.dur_right;
    q.actions_left = q.actions_right - q.actions_w;
    q.index_x = q.row_pad_x + q.rank_w * 0.5f;
    q.art_x = q.row_pad_x + q.rank_w;
    q.text_x = q.art_x + q.art + q.text_gap;
    const float right =
        q.context_w > 0.0f
            ? q.context_left - m.space_3
            : std::min(q.dur_x, q.actions_left) - m.space_2;
    q.text_w = std::max(1.0f, right - q.text_x);
    return q;
}

void draw_queue_now_playing(AppState &state, MpvPlayer &player, float width, bool compact,
                            const UiMetrics &m)
{
    Track track = lyrics_display_track(state);
    if (track.id.empty() &&
        (state.current_title.empty() || state.current_title == "Nothing playing"))
        return;

    const float pad = (compact ? 10.0f : 12.0f) * m.layout_scale;
    const float art = (compact ? 46.0f : 64.0f) * m.layout_scale;
    const float title_base = compact ? 19.0f : 21.0f;
    const float artist_base = compact ? 14.0f : 15.5f;
    const float label_base = compact ? 11.0f : 12.5f;
    const float time_base = compact ? 12.5f : 14.0f;
    const float title_fs = title_base * m.text_scale;
    const float artist_fs = artist_base * m.text_scale;
    const float label_fs = label_base * m.text_scale;
    const float time_fs = time_base * m.text_scale;

    ImFont *medium = g_ui_fonts.medium;
    ImFont *body = g_ui_fonts.body;
    const std::string title_str = track.title.empty() ? "Unknown Title" : track.title;
    const std::string artist_str = track.artist.empty() ? "Unknown Artist" : track.artist;
    const bool unknown_artist = track.artist.empty() || track.artist == "Unknown Artist";

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float card_w = std::max(1.0f, width);
    const float tx = origin.x + pad + art + (compact ? m.space_3 : m.space_4);
    const float tw = std::max(1.0f, origin.x + card_w - pad - tx);

    const bool incoming = state.crossfade_active && state.crossfade_progress >= 0.5f;
    double elapsed = incoming ? state.crossfade_position : player.cached_time_pos();
    double duration = incoming ? state.crossfade_duration : player.cached_duration();
    if (elapsed < 0.0)
        elapsed = 0.0;
    if (duration < 0.0)
        duration = 0.0;
    const std::string time_str =
        fmt_queue_clock((int)elapsed) + " / " +
        (duration > 0.5 ? fmt_queue_clock((int)duration) : std::string("--:--"));

    const float eq_gap = 2.0f * m.layout_scale;
    const float bar_w = std::max(2.0f * m.layout_scale, 2.2f * m.layout_scale);
    const float eq_w = bar_w * 3.0f + eq_gap * 2.0f;
    const float label_gap = m.space_2;
    std::string label_str = "NOW PLAYING";
    const bool mixing_hint =
        state.automix_active && !state.automix_next_title.empty();
    if (mixing_hint)
    {
        label_str = "Mixing into " + state.automix_next_title;
        label_str = ui_ellipsize(medium, label_base, label_str,
                                 std::max(80.0f, tw - eq_w - label_gap));
    }
    const ImVec2 label_sz =
        medium->CalcTextSizeA(label_fs, FLT_MAX, 0.0f, label_str.c_str());
    const std::string title_draw = ui_ellipsize(medium, title_base, title_str, tw);
    const ImVec2 title_sz = medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, title_draw.c_str());
    const ImVec2 time_sz = body->CalcTextSizeA(time_fs, FLT_MAX, 0.0f, time_str.c_str());
    const std::string artist_draw =
        ui_ellipsize(body, artist_base, artist_str,
                     std::max(1.0f, tw - time_sz.x - m.space_2));
    const ImVec2 artist_sz = body->CalcTextSizeA(artist_fs, FLT_MAX, 0.0f, artist_draw.c_str());
    const float bottom_h = std::max(artist_sz.y, time_sz.y);

    const float content_h = label_sz.y + 2.0f * m.layout_scale + title_sz.y +
                            3.0f * m.layout_scale + bottom_h;
    const float card_h = std::max(art, content_h) + pad * 2.0f;

    ImGui::Dummy(ImVec2(card_w, card_h));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 cmin(origin.x, origin.y);
    const ImVec2 cmax(origin.x + card_w, origin.y + card_h);
    const float rr = m.radius_sm;
    dl->AddRectFilled(cmin, cmax, ui_accent_u32(0.08f), rr);
    dl->AddRect(cmin, cmax, ui_with_alpha(ui_border_u32(), 0.80f), rr, 0, 1.0f);

    const ImVec2 amin(cmin.x + pad, cmin.y + (card_h - art) * 0.5f);
    const ImVec2 amax(amin.x + art, amin.y + art);
    std::string thumb = track.thumbnail_url;
    if (thumb.empty() && !track.id.empty() && track.id.rfind("local:", 0) != 0)
        thumb = "https://img.youtube.com/vi/" + track.id + "/hqdefault.jpg";
    ui_draw_cover(dl, thumb, amin, amax, rr, 1.0f, UiIcon::Album, "queue_now", false, true);

    const float content_y = cmin.y + (card_h - content_h) * 0.5f;
    const float label_y = content_y;
    const float title_y = content_y + label_sz.y + 2.0f * m.layout_scale;
    const float bottom_y = title_y + title_sz.y + 3.0f * m.layout_scale;
    const bool playing = state.playing.load();
    const bool anim_on = ui_animations_enabled();
    const bool eq_anim = playing && anim_on;
    const float eq_h = std::max(8.0f * m.layout_scale, label_sz.y * 0.88f);
    const float eq_mid_y = label_y + label_sz.y * 0.5f;
    const float base_y = eq_mid_y + eq_h * 0.5f;
    const float t_eq = eq_anim ? (float)ImGui::GetTime() : 0.0f;
    const float speeds[3] = {5.4f, 7.1f, 6.2f};
    const float phases[3] = {0.0f, 1.9f, 3.7f};
    for (int b = 0; b < 3; ++b)
    {
        const float h01 =
            eq_anim
                ? 0.28f + 0.72f * (0.5f + 0.5f * std::sin(t_eq * speeds[b] + phases[b]))
                : 0.36f;
        const float bh = eq_h * h01;
        const float bx = tx + (float)b * (bar_w + eq_gap);
        dl->AddRectFilled(ImVec2(bx, base_y - bh), ImVec2(bx + bar_w, base_y),
                          ui_accent_u32(eq_anim ? 0.95f
                                                : (playing ? 0.66f : 0.36f)),
                          bar_w * 0.5f);
    }
    if (eq_anim)
        ui_anim_request();

    dl->AddText(medium, label_fs, ImVec2(tx + eq_w + label_gap, label_y),
                mixing_hint ? ui_with_alpha(ui_text_dim_u32(), 0.92f)
                            : ui_with_alpha(ui_accent_text_u32(), 0.98f),
                label_str.c_str());
    dl->AddText(medium, title_fs, ImVec2(tx, title_y),
                ui_with_alpha(ui_text_u32(), 0.96f), title_draw.c_str());
    dl->AddText(body, artist_fs, ImVec2(tx, bottom_y + (bottom_h - artist_sz.y) * 0.5f),
                ui_with_alpha(unknown_artist ? ui_text_muted_u32() : ui_text_dim_u32(),
                              unknown_artist ? 0.86f : 0.94f),
                artist_draw.c_str());
    dl->AddText(body, time_fs,
                ImVec2(cmax.x - pad - time_sz.x, bottom_y + (bottom_h - time_sz.y) * 0.5f),
                ui_with_alpha(ui_text_dim_u32(), 0.88f), time_str.c_str());

    ImGui::Dummy(ImVec2(0.0f, compact ? m.space_2 : m.space_3));
}

void draw_queue_empty(AppState &state, float avail, bool compact, const UiMetrics &m)
{
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float min_h = (compact ? 150.0f : 200.0f) * m.layout_scale;
    const float remaining = ImGui::GetContentRegionAvail().y;
    const float box_h = std::max(min_h, std::min(remaining, 340.0f * m.layout_scale));
    ImGui::Dummy(ImVec2(avail, box_h));

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float cx = origin.x + avail * 0.5f;
    const float icon_cy = origin.y + box_h * 0.30f;
    const float icon_s = (compact ? 28.0f : 32.0f) * m.layout_scale;
    dl->AddCircleFilled(ImVec2(cx, icon_cy), icon_s * 0.82f, ui_overlay_u32(0.035f), 40);
    ui_draw_icon(dl, UiIcon::Queue, ImVec2(cx, icon_cy), icon_s,
                 ui_with_alpha(ui_text_muted_u32(), 0.78f), 1.6f);

    const float title_fs = (compact ? 17.0f : 19.0f) * m.text_scale;
    const std::string title = "Queue is empty";
    const ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, title.c_str());
    const float title_y = icon_cy + icon_s * 0.82f + m.space_3;
    dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(cx - ts.x * 0.5f, title_y),
                ui_with_alpha(ui_text_u32(), 0.88f), title.c_str());

    const float sub_fs = (compact ? 13.0f : 14.0f) * m.text_scale;
    const std::string sub = "Tracks you add will play next";
    const ImVec2 ss = g_ui_fonts.body->CalcTextSizeA(sub_fs, FLT_MAX, 0.0f, sub.c_str());
    const float sub_y = title_y + ts.y + m.space_1;
    dl->AddText(g_ui_fonts.body, sub_fs, ImVec2(cx - ss.x * 0.5f, sub_y),
                ui_text_muted_u32(), sub.c_str());

    const float pill_h = 32.0f * m.layout_scale;
    const float pill_w = queue_pill_width("Start Radio", pill_h, m);
    const ImVec2 ppos(cx - pill_w * 0.5f, sub_y + ss.y + m.space_3);
    if (ui_pill_button("queue_start_radio", "Start Radio", UiIcon::Radio, ppos,
                       ImVec2(pill_w, pill_h), false, 1.0f, true))
    {
        const Track seed = lyrics_display_track(state);
        if (!seed.id.empty() && seed.id.rfind("local:", 0) != 0)
            start_radio_from_track(state, seed);
        else
            ui_activate_tab(state, Tab::Radio);
    }
    (void)origin;
}

void draw_queue_column_labels(float avail, const QueueLayout &ql, const UiMetrics &m,
                              const char *context_label)
{
    const float h = 18.0f * m.layout_scale;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float fs = 12.0f * m.text_scale;
    ImFont *font = g_ui_fonts.medium;
    const ImU32 col = ui_with_alpha(ui_text_dim_u32(), 0.95f);
    auto label_left = [&](const char *text, float x) {
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs, ImVec2(origin.x + x, origin.y + (h - sz.y) * 0.5f),
                    col, text);
    };
    auto label_right = [&](const char *text, float x) {
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs, ImVec2(origin.x + x - sz.x, origin.y + (h - sz.y) * 0.5f),
                    col, text);
    };
    {
        const char *text = "#";
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs,
                    ImVec2(origin.x + ql.index_x - sz.x * 0.5f,
                           origin.y + (h - sz.y) * 0.5f),
                    col, text);
    }
    label_left("TRACK", ql.text_x);
    if (ql.context_w > 0.0f && context_label && context_label[0])
        label_left(context_label, ql.context_left);
    label_right("TIME", ql.dur_right);
    ImGui::Dummy(ImVec2(avail, h + m.space_1));
}

} // namespace

void draw_queue_panel(AppState &state, MpvPlayer &player, bool compact)
{
    const UiMetrics &m = ui_m();
    smooth_scroll_child();
    ui_scroll_top_begin();

    resolve_queue_metadata(state);

    const std::vector<Track> items = state.play_queue;
    const int count = (int)items.size();
    const int total_sec = ui_tracks_duration(items);
    std::string meta = std::to_string(count) + (count == 1 ? " track" : " tracks");
    if (total_sec > 0)
        meta += " \xC2\xB7 " + fmt_queue_total(total_sec);
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);

    // Header metadata / actions. No duplicate "Up Next" title here: the page
    // header or right-panel pill already names the view.
    if (compact)
    {
        if (count > 0)
        {
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const float h = 20.0f * m.layout_scale;
            const float fs = 14.0f * m.text_scale;
            const ImVec2 ts = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0.0f, meta.c_str());
            ImGui::GetWindowDrawList()->AddText(
                g_ui_fonts.body, fs, ImVec2(pos.x, pos.y + (h - ts.y) * 0.5f),
                ui_with_alpha(ui_text_dim_u32(), 0.90f), meta.c_str());
            ImGui::Dummy(ImVec2(avail, h + m.space_2));
        }
    }
    else if (count > 0)
    {
        static char s_queue_playlist_name[128] = "";
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float pill_h = 32.0f * m.layout_scale;
        const float gap = m.space_2;
        const float clear_w = queue_pill_width("Clear queue", pill_h, m);
        const float shuffle_w = queue_pill_width("Shuffle", pill_h, m);
        const float save_w = queue_pill_width("Save playlist", pill_h, m);
        bool show_shuffle = true;
        bool show_save = true;
        const float meta_w = ui_measure_width(g_ui_fonts.body, 15.0f, meta);
        auto actions_width = [&]() {
            return clear_w + (show_shuffle ? gap + shuffle_w : 0.0f) +
                   (show_save ? gap + save_w : 0.0f);
        };
        if (actions_width() + meta_w + m.space_4 > avail)
            show_save = false;
        if (actions_width() + meta_w + m.space_4 > avail)
            show_shuffle = false;
        const float aw = actions_width();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const float meta_fs = 15.0f * m.text_scale;
        const ImVec2 meta_sz =
            g_ui_fonts.body->CalcTextSizeA(meta_fs, FLT_MAX, 0.0f, meta.c_str());
        dl->AddText(g_ui_fonts.body, meta_fs,
                    ImVec2(origin.x, origin.y + (pill_h - meta_sz.y) * 0.5f),
                    ui_with_alpha(ui_text_dim_u32(), 0.90f), meta.c_str());

        float ax = origin.x + avail - aw;
        bool save_clicked = false;
        bool shuffle_clicked = false;
        bool clear_clicked = false;
        if (show_shuffle)
        {
            if (ui_pill_button("queue_shuffle", "Shuffle", UiIcon::Shuffle,
                               ImVec2(ax, origin.y), ImVec2(shuffle_w, pill_h), false,
                               1.0f, count > 1))
                shuffle_clicked = true;
            ax += shuffle_w + gap;
        }
        if (show_save)
        {
            if (ui_pill_button("queue_save_playlist", "Save playlist", UiIcon::Playlist,
                               ImVec2(ax, origin.y), ImVec2(save_w, pill_h), false,
                               1.0f, true))
                save_clicked = true;
            ax += save_w + gap;
        }
        if (ui_pill_button("queue_clear", "Clear queue", UiIcon::Close,
                           ImVec2(ax, origin.y), ImVec2(clear_w, pill_h), false, 1.0f,
                           true))
            clear_clicked = true;
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + pill_h + m.space_3));

        if (shuffle_clicked && state.play_queue.size() > 1)
        {
            static std::mt19937 rng(
                (unsigned)std::chrono::steady_clock::now().time_since_epoch().count());
            std::shuffle(state.play_queue.begin(), state.play_queue.end(), rng);
            state.queue_dirty = true;
            state.automix_reset_requested = true;
            state.repaint_requested = true;
            ui_notify(UiNotifyType::Success, "Queue shuffled", "Up Next has a new order.",
                      3.0f);
        }
        if (clear_clicked)
            queue_clear(state);
        if (save_clicked)
        {
            s_queue_playlist_name[0] = '\0';
            ImGui::OpenPopup("##queue_save_playlist");
        }

        ImGui::SetNextWindowSizeConstraints(ImVec2(290.0f * m.layout_scale, 0.0f),
                                            ImVec2(420.0f * m.layout_scale, FLT_MAX));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.space_3, m.space_3));
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, ui_popup_bg());
        ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
        if (ImGui::BeginPopup("##queue_save_playlist"))
        {
            ui_push_medium(18.0f);
            ImGui::TextUnformatted("Save queue as playlist");
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
            const float content_w = 290.0f * m.layout_scale;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2(m.space_2, m.space_1 + 2.0f * m.layout_scale));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radius_sm);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_c().frame_bg);
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_c().frame_bg_hovered);
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_c().frame_bg_active);
            ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
            ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text);
            ImGui::SetNextItemWidth(content_w);
            const bool enter =
                ImGui::InputTextWithHint("##queue_save_playlist_name", "Playlist name",
                                         s_queue_playlist_name, sizeof(s_queue_playlist_name),
                                         ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleColor(5);
            ImGui::PopStyleVar(2);
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
            const float bh = 30.0f * m.layout_scale;
            const float bw_save = queue_pill_width("Save", bh, m);
            const float bw_cancel = queue_pill_width("Cancel", bh, m);
            const ImVec2 bp = ImGui::GetCursorScreenPos();
            const float bx =
                bp.x + std::max(0.0f, content_w - bw_save - bw_cancel - m.space_2);
            bool do_save = enter;
            if (ui_pill_button("queue_save_confirm", "Save", UiIcon::Check,
                               ImVec2(bx, bp.y), ImVec2(bw_save, bh), true, 1.0f, true))
                do_save = true;
            if (ui_pill_button("queue_save_cancel", "Cancel", UiIcon::Close,
                               ImVec2(bx + bw_save + m.space_2, bp.y),
                               ImVec2(bw_cancel, bh), false, 1.0f, true))
                ImGui::CloseCurrentPopup();
            if (do_save)
            {
                const std::string name = trim_copy(s_queue_playlist_name);
                const std::vector<std::string> names = get_playlist_names();
                if (name.empty())
                {
                    ui_notify(UiNotifyType::Info, "Name a playlist",
                              "Type a name before saving.", 3.0f);
                }
                else if (std::find(names.begin(), names.end(), name) != names.end())
                {
                    ui_notify(UiNotifyType::Info, "Playlist exists",
                              name + " already exists.", 3.5f);
                }
                else if (!state.play_queue.empty())
                {
                    Playlist pl;
                    pl.name = name;
                    pl.tracks = state.play_queue;
                    state.playlists.push_back(pl);
                    save_playlist(name, pl.tracks);
                    wb_sync_playlist(name, pl.tracks);
                    ui_notify(UiNotifyType::Success, "Playlist saved",
                              name + "  \xC2\xB7  " + std::to_string(pl.tracks.size()) +
                                  (pl.tracks.size() == 1 ? " track" : " tracks"),
                              4.0f);
                    s_queue_playlist_name[0] = '\0';
                    state.repaint_requested = true;
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
    }

    if (!compact)
        draw_queue_now_playing(state, player, avail, compact, m);

    if (count == 0)
    {
        draw_queue_empty(state, avail, compact, m);
        return;
    }

    // ---- NEXT UP label and subtle column headers ---------------------------------
    {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float fs = 12.5f * m.text_scale;
        const ImVec2 ts =
            g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, "NEXT UP");
        ImGui::GetWindowDrawList()->AddText(
            g_ui_fonts.medium, fs, pos,
            ui_with_alpha(ui_text_dim_u32(), 0.96f), "NEXT UP");
        ImGui::Dummy(ImVec2(avail, ts.y + m.space_2));
    }

    // The ALBUM column is only useful when enough queued rows actually carry
    // album metadata. Otherwise hide it and return the width to TRACK, or
    // repurpose it as SOURCE when party/video provenance is populated.
    const bool show_album_column =
        !compact && queue_album_density(items) >= 0.20f;
    const bool show_source_column =
        !compact && !show_album_column && queue_source_density(items) >= 0.20f;
    const bool show_context_column = show_album_column || show_source_column;
    const char *context_label =
        show_album_column ? "ALBUM" : (show_source_column ? "SOURCE" : nullptr);

    const QueueLayout ql = compute_queue_layout(avail, compact, m,
                                                show_context_column,
                                                show_source_column);
    if (!compact)
        draw_queue_column_labels(avail, ql, m, context_label);

    const double reveal_start =
        ui_anim_track_list_reveal("queue", items, (uint64_t)(uintptr_t)&state.play_queue);
    const float start_y = ImGui::GetCursorPosY();
    auto kbd_list = ui_kbd::list_begin("queue", count, ql.pitch, 1);
    ImGuiListClipper clipper;
    clipper.Begin(count, ql.pitch);
    ui_kbd::list_include(clipper);

    int pending_move_from = -1;
    int pending_move_to = -1;
    int pending_remove = -1;
    std::string pending_remove_title;

    while (clipper.Step())
    {
        ImGui::SetCursorPosY(start_y + clipper.DisplayStart * ql.pitch);
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const Track &track = items[(size_t)i];
            const bool unresolved_track = is_unresolved_raw_track(track);
            const ImVec2 row_origin = ImGui::GetCursorScreenPos();
            const float row_x = row_origin.x;
            const float row_y = row_origin.y;

            float appear = 1.0f;
            if (ui_animations_enabled() && reveal_start > 0.0)
            {
                const float dur = std::max(0.001f, ui_anim_duration(0.22f));
                const int stag = std::max(0, i - clipper.DisplayStart);
                const float delay =
                    ui_anim_delay(0.018f * (float)std::min(stag, 16));
                const float t = std::clamp(
                    (float)((ImGui::GetTime() - reveal_start - delay) / dur),
                    0.0f, 1.0f);
                appear = ui_anim_ease_out(t);
                if (t < 1.0f)
                    ui_anim_request();
            }
            const float slide = (1.0f - appear) * ui_anim_offset(ui_px(6.0f));
            const float draw_y = row_y + slide;

            const float art_x = row_x + ql.art_x;
            const float art_y = draw_y + (ql.row_h - ql.art) * 0.5f;
            const ImVec2 amin(art_x, art_y);
            const ImVec2 amax(art_x + ql.art, art_y + ql.art);
            const float text_x = row_x + ql.text_x;
            const float text_w = ql.text_w;
            const float more_x = row_x + ql.more_x;
            const float more_y = draw_y + (ql.row_h - ql.more_w) * 0.5f;
            const float action_y = draw_y + (ql.row_h - ql.action_btn) * 0.5f;
            const float actions_left_x = row_x + ql.actions_left;
            const float actions_right_x = row_x + ql.actions_right;
            const float dur_right_x = row_x + ql.dur_right;
            const float context_left_x = row_x + ql.context_left;
            const float context_right_x = row_x + ql.context_right;

            ui_kbd::SuspendItems suspend_items;
            ImGui::PushID(i);
            const ImVec2 row_min(row_x, draw_y);
            const ImVec2 row_max(row_x + ql.full_w, draw_y + ql.row_h);
            ui_kbd::hint_row(i, row_min, row_max);

            // Row hit target. Allow overlap so the fixed '...' slot and hover
            // action buttons can receive their own clicks without shifting.
            ImGui::SetCursorScreenPos(ImVec2(row_x, row_y));
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##queue_row", ImVec2(ql.full_w, ql.row_h),
                                   ImGuiButtonFlags_MouseButtonLeft |
                                       ImGuiButtonFlags_MouseButtonRight);
            const ImGuiID row_id = ImGui::GetItemID();
            const bool row_hovered = ImGui::IsItemHovered();
            const bool row_left_raw = ImGui::IsItemClicked(ImGuiMouseButton_Left);
            const bool row_right_raw = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            const bool row_double_raw = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

            bool drop_received = false;
            int drag_from = -1;
            int drop_to = -1;
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
            {
                ImGui::SetDragDropPayload("P100_QUEUE", &i, sizeof(int));
                ImGui::TextUnformatted(unresolved_track
                                           ? "Loading metadata\xE2\x80\xA6"
                                           : (track.title.empty()
                                                  ? "Unknown Title"
                                                  : track.title.c_str()));
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget())
            {
                if (const ImGuiPayload *payload =
                        ImGui::AcceptDragDropPayload("P100_QUEUE"))
                {
                    drop_received = true;
                    drag_from = *(const int *)payload->Data;
                    drop_to = i;
                }
                ImGui::EndDragDropTarget();
            }

            // Fixed '...' slot.
            ImGui::SetCursorScreenPos(ImVec2(more_x, more_y));
            ImGui::PushID(900);
            ImGui::InvisibleButton("##queue_more", ImVec2(ql.more_w, ql.more_w));
            const bool more_hov = ImGui::IsItemHovered();
            const bool more_clicked = ImGui::IsItemClicked();
            ImGui::PopID();
            if (more_hov)
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("More");
            }

            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const bool window_hovered = ImGui::IsWindowHovered();
            const bool actions_area_hovered =
                window_hovered && mouse.x >= actions_left_x &&
                mouse.x <= actions_right_x && mouse.y >= action_y &&
                mouse.y <= action_y + ql.action_btn && ql.actions_w > 0.0f;
            const bool hovered = row_hovered || actions_area_hovered || more_hov;
            const bool keyboard_focused = ui_kbd::row_focused(i);
            const float hover_t = ui_pill_hover_value(row_id, hovered || keyboard_focused);
            const float vis_hover = hover_t * appear;

            if ((hovered || keyboard_focused) && !track.id.empty())
            {
                if (state.hovered_track_id != track.id)
                {
                    state.hovered_track_id = track.id;
                    state.hovered_track_since = ImGui::GetTime();
                }
                state.hovered_track_frame = ImGui::GetFrameCount();
            }
            else if (!hovered && !keyboard_focused && state.hovered_track_id == track.id)
            {
                state.hovered_track_id.clear();
            }

            bool action_created = false;
            bool action_hov[3] = {false, false, false};
            int action_clicked = -1;
            if (vis_hover > 0.005f || actions_area_hovered)
            {
                action_created = true;
                for (int a = 0; a < 3; ++a)
                {
                    ImGui::SetCursorScreenPos(
                        ImVec2(actions_left_x + (float)a * (ql.action_btn + ql.action_gap),
                               action_y));
                    ImGui::PushID(100 + a);
                    ImGui::InvisibleButton("##queue_action",
                                           ImVec2(ql.action_btn, ql.action_btn));
                    action_hov[a] = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked())
                        action_clicked = a;
                    ImGui::PopID();
                    if (action_hov[a])
                    {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        if (a == 0)
                            ImGui::SetTooltip("Like");
                        else if (a == 1)
                            ImGui::SetTooltip("Play next");
                        else
                            ImGui::SetTooltip("Remove from queue");
                    }
                }
            }

            if (unresolved_track && row_hovered && !actions_area_hovered && !more_hov)
                ImGui::SetTooltip("YouTube ID: %s", track.id.c_str());

            bool widget_click_captured = more_clicked || action_clicked >= 0;
            const bool art_clicked =
                row_left_raw &&
                mouse.x >= amin.x && mouse.x <= amax.x &&
                mouse.y >= amin.y && mouse.y <= amax.y;

            // Apply click actions after recording raw row interactions.
            if (action_clicked == 0)
                toggle_like(state, track);
            else if (action_clicked == 1)
            {
                if (i > 0)
                {
                    pending_move_from = i;
                    pending_move_to = 0;
                }
            }
            else if (action_clicked == 2)
            {
                pending_remove = i;
                pending_remove_title = track.title;
            }

            if (drop_received)
            {
                pending_move_from = drag_from;
                pending_move_to = drop_to;
            }
            if (row_left_raw && !widget_click_captured)
                ui_kbd::row_clicked(i);

            const bool row_activated = ui_kbd::row_activated(i);
            const bool touch_play = row_left_raw && !widget_click_captured &&
                                    ui_touch_tap_recent() && !art_clicked;
            const bool should_play =
                action_clicked < 0 && pending_remove != i &&
                (art_clicked || touch_play ||
                 (row_double_raw && hovered && !widget_click_captured) ||
                 (row_activated && !widget_click_captured));
            if (should_play && !drop_received && pending_remove != i)
                state.queue_play_index = i;

            const ui_kbd::Action nav_action = ui_kbd::row_action(i);
            if (nav_action != ui_kbd::Action::None)
            {
                switch (nav_action)
                {
                case ui_kbd::Action::Like:
                    toggle_like(state, track);
                    break;
                case ui_kbd::Action::Delete:
                    pending_remove = i;
                    pending_remove_title = track.title;
                    break;
                case ui_kbd::Action::MoveUp:
                    if (i > 0)
                    {
                        pending_move_from = i;
                        pending_move_to = i - 1;
                    }
                    break;
                case ui_kbd::Action::MoveDown:
                    if (i + 1 < count)
                    {
                        pending_move_from = i;
                        pending_move_to = i + 1;
                    }
                    break;
                default:
                    break;
                }
            }

            const bool open_menu =
                more_clicked || (row_right_raw && hovered && !actions_area_hovered &&
                                 !more_hov) ||
                ui_kbd::row_menu_requested(i);
            if (open_menu)
                ImGui::OpenPopup("TrackContextMenu");

            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (keyboard_focused)
                ui_kbd::draw_ring(row_min, row_max, m.radius_sm);
            if (vis_hover > 0.001f)
                dl->AddRectFilled(row_min, row_max,
                                  ui_accent_u32(0.070f * vis_hover * appear),
                                  m.radius_sm);

            // Index / drag grip.
            if (ql.rank_w > 0.0f)
            {
                const float idx_alpha =
                    appear * (1.0f - std::clamp(vis_hover, 0.0f, 1.0f));
                if (idx_alpha > 0.01f)
                {
                    char idx[16];
                    std::snprintf(idx, sizeof(idx), "%d", i + 1);
                    const float fs = 14.5f * m.text_scale;
                    const ImVec2 isz = g_ui_fonts.medium->CalcTextSizeA(
                        fs, FLT_MAX, 0.0f, idx);
                    dl->AddText(g_ui_fonts.medium, fs,
                                ImVec2(row_x + ql.index_x - isz.x * 0.5f,
                                       draw_y + (ql.row_h - isz.y) * 0.5f),
                                ui_with_alpha(ui_text_muted_u32(), idx_alpha), idx);
                }
                const float grip_a = appear * std::clamp(vis_hover, 0.0f, 1.0f);
                if (grip_a > 0.01f)
                {
                    const float dot_r = 1.25f * m.layout_scale;
                    const float gx = row_x + ql.index_x;
                    const float gy = draw_y + ql.row_h * 0.5f;
                    const float step = 5.0f * m.layout_scale;
                    for (int gyi = -1; gyi <= 1; ++gyi)
                        for (int gxi = 0; gxi < 2; ++gxi)
                        {
                            const ImVec2 dp(gx + ((float)gxi - 0.5f) * step * 1.3f,
                                            gy + (float)gyi * step);
                            dl->AddCircleFilled(dp, dot_r,
                                                ui_with_alpha(ui_text_dim_u32(), grip_a),
                                                12);
                        }
                }
            }

            // Thumbnail + hover Play overlay.
            std::string thumb = track.thumbnail_url;
            if (thumb.empty() && !track.id.empty() && track.id.rfind("local:", 0) != 0)
                thumb = "https://img.youtube.com/vi/" + track.id + "/hqdefault.jpg";
            ui_draw_cover(dl, thumb, amin, amax, m.radius_sm, appear, UiIcon::Album,
                          "queue_row", false, false);
            if (vis_hover > 0.001f)
            {
                dl->AddRectFilled(amin, amax,
                                  IM_COL32(0, 0, 0, (int)(112.0f * vis_hover)), m.radius_sm);
                const ImVec2 pc((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);
                const float badge_r = ql.art * 0.28f;
                dl->AddCircleFilled(pc, badge_r,
                                    ui_accent_u32(0.95f * vis_hover), 24);
                const float icon_s = ql.art * 0.26f;
                ui_draw_icon(dl, UiIcon::Play,
                             ImVec2(pc.x + 1.0f * m.layout_scale, pc.y), icon_s,
                             ui_with_alpha(ui_col(ui_c().on_accent), vis_hover),
                             queue_icon_thickness(icon_s));
            }

            // Title + artist.
            std::string title_str;
            std::string artist_str;
            bool unknown_artist = false;
            if (unresolved_track)
            {
                title_str = "Loading metadata\xE2\x80\xA6";
                artist_str = "YouTube video";
                unknown_artist = true;
            }
            else
            {
                title_str = track.title.empty() ? "Unknown Title" : track.title;
                artist_str = track.artist.empty() ? "Unknown Artist" : track.artist;
                unknown_artist = track.artist.empty() || track.artist == "Unknown" ||
                                 track.artist == "Unknown Artist";
                if (track.is_video)
                    artist_str = "Video  \xC2\xB7  " + artist_str;
            }
            const std::string title_draw =
                ui_ellipsize(g_ui_fonts.medium, ql.title_base, title_str, text_w);
            const std::string artist_draw =
                ui_ellipsize(g_ui_fonts.body, ql.meta_base, artist_str, text_w);
            const float title_fs = ql.title_base * m.text_scale;
            const float meta_fs = ql.meta_base * m.text_scale;
            const float block_h = ql.title_line + ql.inner_gap + ql.meta_line;
            const float ty = draw_y + (ql.row_h - block_h) * 0.5f;
            dl->PushClipRect(ImVec2(text_x - 2.0f, draw_y),
                             ImVec2(text_x + text_w + 2.0f, draw_y + ql.row_h), true);
            dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(text_x, ty),
                        unresolved_track
                            ? ui_with_alpha(ui_text_muted_u32(), 0.90f * appear)
                            : ui_with_alpha(ui_text_u32(), appear),
                        title_draw.c_str());
            dl->AddText(g_ui_fonts.body, meta_fs,
                        ImVec2(text_x, ty + ql.title_line + ql.inner_gap),
                        ui_with_alpha(unknown_artist ? ui_text_muted_u32() : ui_text_dim_u32(),
                                      unknown_artist ? 0.84f * appear : appear),
                        artist_draw.c_str());
            dl->PopClipRect();

            // Optional album/source column (full-page only), which fades out
            // as the hover actions appear in the same fixed slot.
            if (ql.context_w > 0.0f)
            {
                std::string ctx_text;
                if (ql.context_is_source)
                {
                    if (track.from_party)
                        ctx_text = track.requested_by.empty()
                                       ? "Party request"
                                       : "Party request  \xC2\xB7  " +
                                             track.requested_by;
                    else if (track.is_video)
                        ctx_text = "Video";
                    else if (!track.album.empty())
                        ctx_text = track.album;
                    else
                        ctx_text = "\xE2\x80\x94";
                }
                else if (track.from_party)
                    ctx_text = track.requested_by.empty()
                                   ? "Party request"
                                   : "Party request  \xC2\xB7  " + track.requested_by;
                else if (!track.album.empty())
                    ctx_text = track.album;
                else if (track.is_video)
                    ctx_text = "Video";
                else
                    ctx_text = "\xE2\x80\x94";
                const std::string ctx_draw = ui_ellipsize(
                    g_ui_fonts.body, ql.meta_base, ctx_text, ql.context_w);
                const float ctx_alpha =
                    appear * (1.0f - std::clamp(vis_hover, 0.0f, 1.0f));
                if (ctx_alpha > 0.01f)
                {
                    const ImVec2 csz = g_ui_fonts.body->CalcTextSizeA(
                        meta_fs, FLT_MAX, 0.0f, ctx_draw.c_str());
                    dl->PushClipRect(ImVec2(context_left_x - 2.0f, draw_y),
                                     ImVec2(context_right_x + 2.0f, draw_y + ql.row_h),
                                     true);
                    dl->AddText(g_ui_fonts.body, meta_fs,
                                ImVec2(context_left_x,
                                       draw_y + (ql.row_h - csz.y) * 0.5f),
                                ui_with_alpha(ui_text_muted_u32(), ctx_alpha * 0.92f),
                                ctx_draw.c_str());
                    dl->PopClipRect();
                }
            }

            // Fixed-width duration. In the compact panel it makes room for
            // the hover actions by fading out; full-page keeps it anchored.
            if (track.duration_sec > 0)
            {
                const std::string dur = ui_format_duration(track.duration_sec);
                const float dur_alpha =
                    appear * (compact ? (1.0f - std::clamp(vis_hover, 0.0f, 1.0f))
                                      : 1.0f);
                if (dur_alpha > 0.01f)
                {
                    const ImVec2 dsz = g_ui_fonts.body->CalcTextSizeA(
                        meta_fs, FLT_MAX, 0.0f, dur.c_str());
                    dl->AddText(g_ui_fonts.body, meta_fs,
                                ImVec2(dur_right_x - dsz.x,
                                       draw_y + (ql.row_h - dsz.y) * 0.5f),
                                ui_with_alpha(ui_text_dim_u32(), dur_alpha * 0.92f),
                                dur.c_str());
                }
            }

            // Hover action buttons: Heart, Move to top, Remove.
            const float qa = appear * std::clamp(vis_hover, 0.0f, 1.0f);
            if (action_created && qa > 0.001f)
            {
                const bool liked = is_track_liked(state, track.id);
                const UiIcon icons[3] = {UiIcon::Heart, UiIcon::MoveTop, UiIcon::Close};
                for (int a = 0; a < 3; ++a)
                {
                    const ImVec2 bmin(actions_left_x +
                                          (float)a * (ql.action_btn + ql.action_gap),
                                      action_y);
                    const ImVec2 bmax(bmin.x + ql.action_btn,
                                      bmin.y + ql.action_btn);
                    const bool active = a == 0 && liked;
                    if (active)
                        dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.95f * qa),
                                          m.radius_sm);
                    else if (action_hov[a])
                        dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.10f * qa),
                                          m.radius_sm);
                    const ImU32 col =
                        active
                            ? ui_with_alpha(ui_col(ui_c().on_accent), qa)
                            : ui_with_alpha(action_hov[a] ? ui_text_u32()
                                                           : ui_text_dim_u32(),
                                            qa);
                    const float icon_s = ql.action_btn * 0.52f;
                    ui_draw_icon(dl, icons[a],
                                 ImVec2((bmin.x + bmax.x) * 0.5f,
                                        (bmin.y + bmax.y) * 0.5f),
                                 icon_s, col, queue_icon_thickness(icon_s));
                }
            }

            // Fixed '...' slot (anchored at all times).
            if (more_hov)
                dl->AddRectFilled(ImVec2(more_x, more_y),
                                  ImVec2(more_x + ql.more_w, more_y + ql.more_w),
                                  ui_accent_u32(0.10f * appear), m.radius_sm);
            {
                const float icon_s = ql.more_w * 0.52f;
                ui_draw_icon(dl, UiIcon::More,
                             ImVec2(more_x + ql.more_w * 0.5f,
                                    more_y + ql.more_w * 0.5f),
                             icon_s,
                             ui_with_alpha(more_hov ? ui_text_u32() : ui_text_muted_u32(),
                                           appear),
                             queue_icon_thickness(icon_s));
            }

            ui_track_context_menu(state, track, false, false, nullptr, nullptr, nullptr);
            ImGui::PopID();
            ImGui::SetCursorScreenPos(
                ImVec2(row_origin.x, row_y + ql.pitch));
        }
    }

    if (pending_move_from >= 0 && pending_move_to >= 0)
    {
        const int moved_to = pending_move_to;
        queue_move(state, pending_move_from, pending_move_to);
        ui_kbd::row_clicked(moved_to);
    }
    if (pending_remove >= 0)
    {
        queue_remove_at(state, pending_remove);
        ui_notify(UiNotifyType::Success, "Removed from queue",
                  pending_remove_title.empty()
                      ? "Removed from Up Next."
                      : pending_remove_title + " removed from Up Next.",
                  3.0f);
    }

    // Compact edge fades: about 0.7x a row (clamped to 32-44px) so the last
    // visible row stays legible behind the bottom player bar. The top fade
    // only appears once the list has scrolled away from the top.
    const bool fade_enabled = state.settings.edge_fade_height > 0.5f;
    const float fade_h =
        fade_enabled
            ? std::min(std::clamp(ql.row_h * 0.72f, 32.0f * m.layout_scale,
                                  44.0f * m.layout_scale),
                       ImGui::GetWindowSize().y * 0.14f)
            : 0.0f;
    ImGui::Dummy(ImVec2(0.0f, m.space_4 + fade_h));

    if (fade_h > 1.0f && ImGui::GetScrollMaxY() > 1.0f)
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const float top_h = std::min(fade_h, 30.0f * m.layout_scale);
        if (ImGui::GetScrollY() > 1.0f)
            ui_draw_vertical_fade(dl, ImVec2(wp.x, wp.y),
                                  ImVec2(wp.x + ws.x, wp.y + top_h), true, 0.50f);
        ui_draw_vertical_fade(dl, ImVec2(wp.x, wp.y + ws.y - fade_h),
                              ImVec2(wp.x + ws.x, wp.y + ws.y), false, 0.70f);
    }
}
