#include "ui.h"
#include "tunables.h"
#include "imgui_internal.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_layout.h"
#include "ui_theme.h"
#include "ytdlp.h"
#include "library.h"
#include "tasks.h"
#include "texture.h"
#include "paths.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

static std::vector<Track> filter_tracks_locally(const std::vector<Track> &tracks, const std::string &query)
{
    std::vector<Track> results;
    if (tracks.empty() || query.empty())
        return results;

    std::string q_lower = query;
    std::transform(q_lower.begin(), q_lower.end(), q_lower.begin(), ::tolower);
    for (const auto &t : tracks)
    {
        std::string title_lower = t.title;
        std::string artist_lower = t.artist;
        std::transform(title_lower.begin(), title_lower.end(), title_lower.begin(), ::tolower);
        std::transform(artist_lower.begin(), artist_lower.end(), artist_lower.begin(), ::tolower);
        if (title_lower.find(q_lower) != std::string::npos ||
            artist_lower.find(q_lower) != std::string::npos)
            results.push_back(t);
    }
    return results;
}

static void on_search_edit(AppState &s, bool commit = false);

// Which buffer the search fields edit. With "Search only on Enter" this is a
// draft that is copied into search_buffer (the displayed query) on commit.
static char *search_edit_buffer(AppState &s)
{
    return s.settings.search_on_enter ? s.search_draft : s.search_buffer;
}

static double s_last_edit_time = 0.0;
static bool s_pending_search = false;
static bool s_pending_commit = false;

static void reset_search_context(AppState &s)
{
    s.search_buffer[0] = '\0';
    s.search_draft[0] = '\0';
    s.local_search_active = false;
    s.local_search_results.clear();
    s.search_dirty = false;
    s.queued_search.clear();
    s.artist_search_active = false;
    s.artist_search_dirty = false;
    s.artist_search_loading = false;
    s.queued_artist_search.clear();
    std::atomic_store(&s.artist_search_results,
                      std::make_shared<const std::vector<ArtistSummary>>());
    s.search_promote_id.store(-1);
    s.search_prefetch_id.store(-1);
    s.queued_search_prefetch = false;
    std::atomic_store(&s.search_prefetch_results,
                      std::make_shared<const std::vector<Track>>());
    std::atomic_store(&s.search_prefetch_album_results,
                      std::make_shared<const std::vector<AlbumSummary>>());
    std::atomic_store(&s.search_prefetch_artist_results,
                      std::make_shared<const std::vector<ArtistSummary>>());
    std::atomic_store(&s.search_prefetch_top, std::make_shared<const TopResult>());
    ++s.search_id;
}

void ui_reset_search(AppState &s)
{
    reset_search_context(s);
    ui_bump_page_epoch();
    s.search_loading = false;
    std::atomic_store(&s.search_album_results,
                      std::make_shared<const std::vector<AlbumSummary>>());
    std::atomic_store(&s.search_artist_results,
                      std::make_shared<const std::vector<ArtistSummary>>());
}

void ui_set_search(AppState &s, const std::string &query)
{
    std::snprintf(s.search_buffer, sizeof(s.search_buffer), "%s", query.c_str());
    std::snprintf(s.search_draft, sizeof(s.search_draft), "%s", query.c_str());
    on_search_edit(s, true);
    // Recent searches and suggestion picks are explicit commits: run now.
    s_last_edit_time = 0.0;
    s_pending_search = true;
}

static void activate_tab(AppState &s, Tab tab)
{
    if (tab == Tab::Queue && s.current_tab != Tab::Queue)
        s.pre_queue_tab = s.current_tab;
    reset_search_context(s);
    s.selected_track_ids.clear();
    s.selection_context.clear();
    s.selection_anchor.clear();
    s.current_tab = tab;

    switch (tab)
    {
    case Tab::Home:
        s.current_playlist_source = PlaylistSource::HOME;
        break;
    case Tab::Downloads:
        s.current_playlist_source = PlaylistSource::DOWNLOADS;
        if (!s.downloaded_loaded)
            load_downloaded_tracks(s);
        break;
    case Tab::Radio:
        s.current_playlist_source = PlaylistSource::RADIO;
        break;
    case Tab::Podcasts:
        s.current_playlist_source = PlaylistSource::PODCAST;
        load_podcast_library(s);
        break;
    case Tab::Liked:
        s.current_playlist_source = PlaylistSource::LIKED;
        break;
    case Tab::Playlists:
        s.playlists.clear();
        for (const auto &name : get_playlist_names())
        {
            Playlist pl;
            pl.name = name;
            pl.tracks = load_playlist_tracks(name);
            s.playlists.push_back(pl);
        }
        if (s.selected_playlist_index >= (int)s.playlists.size())
            s.selected_playlist_index = -1;
        if (s.selected_playlist_index >= 0)
            s.current_playlist_source = PlaylistSource::PLAYLIST;
        break;
    case Tab::History:
        s.current_playlist_source = PlaylistSource::HISTORY;
        // Freeze what the tab shows for this visit: playing a row moves it
        // to the front of the live history, which would otherwise reshuffle
        // the list under the user's cursor.
        s.history_view = std::make_shared<const std::vector<Track>>(s.playback_history);
        break;
    case Tab::Stats:
        s.current_playlist_source = PlaylistSource::STATS;
        s.stats_dirty = true;
        s.stats_refresh_requested = true;
        break;
    case Tab::Studio:
        s.current_playlist_source = PlaylistSource::STUDIO;
        break;
    case Tab::Queue:
        break;
    default:
        break;
    }
    ui_history_navigate_current(s);
}

// Public entry point for keyboard navigation (Ctrl+1..9 and similar).
void ui_activate_tab(AppState &state, Tab tab)
{
    activate_tab(state, tab);
    ui_kbd::request_default_focus();
}

static float mixf(float a, float b, float t)
{
    return a + (b - a) * t;
}

static float sidebar_text_alpha(float sidebar_t)
{
    return std::clamp((sidebar_t - 0.35f) / 0.45f, 0.0f, 1.0f);
}

static float sidebar_divider_alpha(float sidebar_t)
{
    return std::clamp((0.35f - sidebar_t) / 0.35f, 0.0f, 1.0f);
}

static float sidebar_playlist_factor(float sidebar_t)
{
    return std::clamp((sidebar_t - 0.15f) / 0.70f, 0.0f, 1.0f);
}

static float sidebar_nav_h(const UiMetrics &m, float sidebar_t)
{
    const float label_h = g_ui_fonts.medium
                              ? g_ui_fonts.medium->CalcTextSizeA(20.0f * m.text_scale,
                                                                 FLT_MAX, 0.0f, "Ag")
                                    .y
                              : 0.0f;
    const float expanded = std::max({m.control_h, m.row_art * 0.82f,
                                     label_h + m.space_2 * 1.5f});
    const float rail = std::max(36.0f * m.layout_scale,
                                24.0f * m.layout_scale + m.space_2 * 1.5f);
    return mixf(rail, expanded, sidebar_t);
}

static void nav_item(AppState &state, Tab tab, UiIcon icon, const char *label,
                     float sidebar_t, float sidebar_x, bool active_override = false,
                     bool active_value = false)
{
    const UiMetrics &m = ui_m();
    const AppLayout l = ui_compute_layout(state, ImGui::GetIO());
    const bool active = active_override ? active_value : state.current_tab == tab;
    const float h = sidebar_nav_h(m, sidebar_t);
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float text_alpha = sidebar_text_alpha(sidebar_t);
    ImGui::InvisibleButton(label, ImVec2(w, h));
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_sm);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::IsItemClicked() || kb.activated)
    {
        activate_tab(state, tab);
        // Keyboard users expect to land in the page they just opened.
        ui_kbd::request_default_focus();
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (active)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), ui_accent_u32(0.13f),
                          m.radius_sm);
    else if (hovered)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          ui_overlay_u32(kb.focused ? 0.09f : 0.055f), m.radius_sm);

    const float icon_size = std::min(22.0f * m.layout_scale,
                                     std::max(20.0f * m.layout_scale, h * 0.56f));
    const float collapsed_cx = sidebar_x + l.sidebar_rail_w * 0.5f;
    const float expanded_cx = pos.x + m.space_3 + icon_size * 0.5f;
    const float icon_x = mixf(collapsed_cx, expanded_cx, sidebar_t);
    const ImU32 col = active ? ui_accent_text_u32()
                             : (hovered ? ui_text_u32() : ui_text_dim_u32());
    const ImU32 icon_col =
        active ? ui_accent_text_u32()
               : ui_with_alpha(ui_text_u32(), hovered ? 0.92f : 0.75f);
    ui_draw_icon(dl, icon, ImVec2(icon_x, pos.y + h * 0.5f), icon_size, icon_col, 1.65f);

    if (text_alpha > 0.01f)
    {
        const float slide = -6.0f * m.layout_scale * (1.0f - text_alpha);
        const float tx = pos.x + m.space_3 + icon_size + m.space_3 + slide;
        const float tw = std::max(0.0f, pos.x + w - tx - m.space_2);
        if (tw > 8.0f)
        {
            const float fs = 20.0f * m.text_scale;
            std::string txt = ui_ellipsize(g_ui_fonts.medium, 20.0f, label, tw);
            ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt.c_str());
            dl->AddText(g_ui_fonts.medium, fs, ImVec2(tx, pos.y + (h - ts.y) * 0.5f),
                        ui_with_alpha(col, text_alpha), txt.c_str());
        }
    }
    if (hovered && sidebar_t < 0.25f)
        ImGui::SetTooltip("%s", label);
}

static void section_label(const char *label, bool fold_away, float sidebar_t,
                          bool show_separator)
{
    const UiMetrics &m = ui_m();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float avail_w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float fs = 18.0f * m.text_scale;
    const ImVec2 ts = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
    // Measure a stable line box rather than the label's own glyph extents so
    // "BROWSE" and "LIBRARY" share the same animated slot height.
    const float line_h = g_ui_fonts.body
                             ? g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0.0f, "Ag").y
                             : ts.y;
    const float expanded_h =
        std::max({18.0f * m.layout_scale, ts.y, line_h});
    const float alpha = fold_away ? sidebar_playlist_factor(sidebar_t)
                                  : sidebar_text_alpha(sidebar_t);

    if (fold_away)
    {
        const float factor = sidebar_playlist_factor(sidebar_t);
        const float slot_h = expanded_h * factor;
        ImDrawList *dl = ImGui::GetWindowDrawList();
        if (alpha > 0.01f && slot_h > 0.5f)
        {
            std::string txt = ui_ellipsize(g_ui_fonts.body, 18.0f, label, avail_w);
            dl->PushClipRect(origin, ImVec2(origin.x + avail_w, origin.y + slot_h), true);
            dl->AddText(g_ui_fonts.body, fs,
                        ImVec2(origin.x, origin.y + (slot_h - ts.y) * 0.5f),
                        ui_with_alpha(ui_text_muted_u32(), alpha), txt.c_str());
            dl->PopClipRect();
        }
        ImGui::Dummy(ImVec2(avail_w, slot_h));
        return;
    }

    // Keep the full text-height slot reserved for the whole morph. Shrinking
    // it as the label fades makes the following group of rows visibly jump
    // upward; holding the measured line box makes them glide with the rows
    // above instead.
    const float slot_h = expanded_h;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float div_alpha = sidebar_divider_alpha(sidebar_t);
    if (show_separator && div_alpha > 0.01f)
    {
        const float cx = origin.x + avail_w * 0.5f;
        const float half = 10.0f * m.layout_scale;
        const float cy = origin.y + slot_h * 0.5f;
        dl->AddLine(ImVec2(cx - half, cy), ImVec2(cx + half, cy),
                    ui_overlay_u32(0.14f * div_alpha), 1.0f);
    }
    if (alpha > 0.01f)
    {
        std::string txt = ui_ellipsize(g_ui_fonts.body, 18.0f, label, avail_w);
        dl->PushClipRect(origin, ImVec2(origin.x + avail_w, origin.y + slot_h), true);
        dl->AddText(g_ui_fonts.body, fs,
                    ImVec2(origin.x, origin.y + (slot_h - ts.y) * 0.5f),
                    ui_with_alpha(ui_text_muted_u32(), alpha), txt.c_str());
        dl->PopClipRect();
    }
    ImGui::Dummy(ImVec2(avail_w, slot_h));
}

static void sidebar_playlist(AppState &state, Playlist &pl, int index, float sidebar_t)
{
    const UiMetrics &m = ui_m();
    const float factor = sidebar_playlist_factor(sidebar_t);
    if (factor <= 0.01f)
        return;
    const float base_h = std::max(m.control_h * 0.88f, 31.0f * m.layout_scale);
    const float h = base_h * factor;
    if (h < 1.0f)
        return;
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    std::string id = "##pl_" + std::to_string(index);
    ImGui::PushID(index);
    ImGui::InvisibleButton(id.c_str(), ImVec2(w, h),
                           ImGuiButtonFlags_MouseButtonLeft |
                               ImGuiButtonFlags_MouseButtonRight);
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_sm);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;
    const bool active = state.current_tab == Tab::Playlists &&
                        state.selected_playlist_index == index;
    if (clicked)
    {
        ui_invalidate_forward(state);
        state.current_tab = Tab::Playlists;
        state.selected_playlist_index = index;
        state.playlists_youtube_id.clear();
        state.current_playlist_source = PlaylistSource::PLAYLIST;
        state.selected_track_ids.clear();
        state.selection_context.clear();
        state.selection_anchor.clear();
        reset_search_context(state);
        ui_history_navigate_current(state);
        ui_kbd::request_default_focus();
    }
    if (hovered && factor > 0.5f && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        ImGui::OpenPopup("##sidebar_playlist_ctx");
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float rounding = std::min(m.radius_sm, h * 0.5f);
    if (active)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          ui_with_alpha(ui_accent_u32(0.13f), factor), rounding);
    else if (hovered)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          ui_with_alpha(ui_overlay_u32(kb.focused ? 0.09f : 0.055f),
                                        factor), rounding);
    dl->PushClipRect(pos, ImVec2(pos.x + w, pos.y + h), true);
    const float fs = 18.0f * m.text_scale;
    std::string txt =
        ui_ellipsize(g_ui_fonts.medium, 18.0f, pl.name, std::max(1.0f, w - m.space_4 * 2.0f));
    ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt.c_str());
    const ImU32 col = active ? ui_accent_text_u32()
                             : (hovered ? ui_text_u32() : ui_text_dim_u32());
    dl->AddText(g_ui_fonts.medium, fs, ImVec2(pos.x + m.space_4, pos.y + (h - ts.y) * 0.5f),
                ui_with_alpha(col, factor), txt.c_str());
    dl->PopClipRect();
    ui_playlist_context_menu(state, index, "##sidebar_playlist_ctx");
    ImGui::PopID();
}

// YouTube playlists in the sidebar. Selecting one opens the unified Playlists
// tab with that row active in the right pane.
static void sidebar_youtube_playlist(AppState &state, const YouTubePlaylist &pl,
                                     int index, float sidebar_t)
{
    const UiMetrics &m = ui_m();
    const float factor = sidebar_playlist_factor(sidebar_t);
    if (factor <= 0.01f)
        return;
    const float base_h = std::max(m.control_h * 0.88f, 31.0f * m.layout_scale);
    const float h = base_h * factor;
    if (h < 1.0f)
        return;
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(600000 + index);
    ImGui::InvisibleButton("##sidebar_yt_playlist", ImVec2(w, h),
                           ImGuiButtonFlags_MouseButtonLeft |
                               ImGuiButtonFlags_MouseButtonRight);
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_sm);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;
    const bool active = state.current_tab == Tab::Playlists &&
                        state.playlists_youtube_id == pl.id;
    if (hovered && factor > 0.5f && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
        state.playlists_youtube_id = pl.id;
        state.selected_playlist_index = -1;
        state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
        ImGui::OpenPopup("##sidebar_yt_ctx");
    }
    if (clicked)
    {
        ui_invalidate_forward(state);
        state.current_tab = Tab::Playlists;
        state.playlists_youtube_id = pl.id;
        state.selected_playlist_index = -1;
        state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
        state.selected_track_ids.clear();
        state.selection_context.clear();
        state.selection_anchor.clear();
        reset_search_context(state);
        ui_history_navigate_current(state);
        ui_kbd::request_default_focus();
        state.repaint_requested = true;
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float rounding = std::min(m.radius_sm, h * 0.5f);
    if (active)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          ui_with_alpha(ui_accent_u32(0.13f), factor), rounding);
    else if (hovered)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          ui_with_alpha(ui_overlay_u32(kb.focused ? 0.09f : 0.055f),
                                        factor), rounding);
    dl->PushClipRect(pos, ImVec2(pos.x + w, pos.y + h), true);
    const float icon_s = std::min(20.0f * m.layout_scale, h * 0.54f);
    const ImU32 video_icon_col =
        active ? ui_accent_text_u32()
               : ui_with_alpha(ui_text_u32(), hovered ? 0.92f : 0.75f);
    ui_draw_icon(dl, UiIcon::Video,
                 ImVec2(pos.x + m.space_3 + icon_s * 0.5f, pos.y + h * 0.5f),
                 icon_s, ui_with_alpha(video_icon_col, factor), 1.65f);
    const float tx = pos.x + m.space_3 + icon_s + m.space_2;
    const float count_w = 34.0f * m.layout_scale;
    std::string txt = ui_ellipsize(g_ui_fonts.medium, 18.0f,
                                   pl.title.empty() ? "Untitled" : pl.title,
                                   std::max(1.0f, w - (tx - pos.x) - count_w - m.space_2));
    const float fs = 18.0f * m.text_scale;
    ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt.c_str());
    const ImU32 col = active ? ui_accent_text_u32()
                             : (hovered ? ui_text_u32() : ui_text_dim_u32());
    dl->AddText(g_ui_fonts.medium, fs,
                ImVec2(tx, pos.y + (h - ts.y) * 0.5f),
                ui_with_alpha(col, factor), txt.c_str());
    if (pl.count > 0)
    {
        const std::string count = std::to_string(pl.count);
        ImVec2 cs = g_ui_fonts.medium->CalcTextSizeA(14.0f * m.text_scale, FLT_MAX,
                                                     0.0f, count.c_str());
        dl->AddText(g_ui_fonts.medium, 14.0f * m.text_scale,
                    ImVec2(pos.x + w - cs.x - m.space_2,
                           pos.y + (h - cs.y) * 0.5f),
                    ui_with_alpha(active ? ui_with_alpha(ui_accent_text_u32(), 0.90f)
                                         : ui_with_alpha(ui_text_muted_u32(), 0.95f),
                                  factor),
                    count.c_str());
    }
    dl->PopClipRect();
    ui_youtube_playlist_context_menu(state, pl.id, "##sidebar_yt_ctx");
    ImGui::PopID();
}

static void sidebar_theme_toggle(AppState &state, ImVec2 center, float sidebar_t)
{
    const UiMetrics &m = ui_m();
    const double now = ImGui::GetTime();
    static double s_click_time = -10.0;
    static UiIcon s_old_icon = UiIcon::Sun;

    const bool target_light = state.settings.day_mode;
    const UiIcon target_icon = target_light ? UiIcon::Moon : UiIcon::Sun;

    const float spin_t = (float)(now - s_click_time);
    const bool animating = (spin_t >= 0.0f && spin_t < 0.5f);
    const float progress = animating ? (spin_t / 0.5f) : 1.0f;

    const float size = m.control_h;
    const ImVec2 pos(center.x - size * 0.5f, center.y - size * 0.5f);
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton("##sidebar_theme_btn", ImVec2(size, size));
    const ui_kbd::ItemResult kb = ui_kbd::item(m.control_h * 0.5f);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;
    if (hovered)
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (sidebar_t < 0.25f)
            ImGui::SetTooltip("Toggle theme");
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(center.x - size, center.y - size),
                     ImVec2(center.x + size, center.y + size), true);
    const float radius = size * 0.48f;
    dl->AddCircleFilled(center, radius,
                        hovered ? ui_accent_u32(0.14f) : ui_overlay_u32(0.045f), 28);
    if (hovered)
        dl->AddCircle(center, radius, ui_accent_u32(0.40f), 28, 1.0f);
    const float icon_sz = 18.0f * m.layout_scale;
    const ImU32 icol = hovered ? ui_accent_text_u32()
                               : ui_with_alpha(ui_text_u32(), 0.75f);
    if (animating)
    {
        const float old_alpha = 1.0f - progress;
        const float old_rot = progress * 3.14159265f;
        ui_draw_icon(dl, s_old_icon, center, icon_sz,
                     ui_with_alpha(icol, old_alpha), 1.6f, old_rot);
        ui_draw_icon(dl, target_icon, center, icon_sz,
                     ui_with_alpha(icol, progress), 1.6f, 0.0f);
    }
    else
    {
        ui_draw_icon(dl, target_icon, center, icon_sz, icol, 1.6f, 0.0f);
    }
    dl->PopClipRect();

    if (clicked)
    {
        s_old_icon = target_icon;
        state.settings.day_mode = !state.settings.day_mode;
        save_settings(state.settings);
        s_click_time = now;
        ui_anim_request();
    }
    if (animating)
        ui_anim_request();
}

void draw_sidebar(AppState &state)
{
    const AppLayout l = ui_compute_layout(state, ImGui::GetIO());
    const UiMetrics &m = ui_m();
    const float t = l.sidebar_t;
    const float text_alpha = sidebar_text_alpha(t);
    ensure_youtube_playlists(state);

    ScopedNoMinSize no_min_size;
    ImGui::SetNextWindowPos(l.sidebar_pos);
    ImGui::SetNextWindowSize(l.sidebar_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.space_3, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, m.space_1 * 0.55f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_backdrop_window_bg());
    ImGui::Begin("Sidebar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float pad = m.space_3;

    // Tonal sidebar surface (slightly darker) + ultra-faint edge instead of a
    // harsh full-height divider.
    const bool light = ui_theme_is_light();
    dl->AddRectFilled(wp, ImVec2(wp.x + ws.x, wp.y + ws.y),
                      light ? IM_COL32(0, 0, 0, 6) : IM_COL32(0, 0, 0, 34));
    if (state.settings.classic_separators)
        dl->AddLine(ImVec2(wp.x + ws.x - 1.0f, wp.y),
                    ImVec2(wp.x + ws.x - 1.0f, wp.y + ws.y),
                    ui_overlay_u32(0.05f), 1.0f);

    // ---- Brand header: logo glides from left-aligned to rail-centred ----
    const float logo_h = std::min(l.header_h, std::max(m.control_h, 34.0f * m.layout_scale));
    const ImVec2 logo_pos(wp.x + pad, wp.y + (l.header_h - logo_h) * 0.5f);
    const float avail_w = std::max(1.0f, ws.x - pad * 2.0f);
    ImGui::SetCursorScreenPos(logo_pos);
    ImGui::InvisibleButton("##brand", ImVec2(avail_w, std::max(1.0f, logo_h)));
    const bool brand_hover = ImGui::IsItemHovered();
    const bool brand_click = ImGui::IsItemClicked();
    if (brand_hover)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (brand_click)
    {
        if (l.sidebar_rail)
        {
            state.sidebar_collapsed = false;
            state.sidebar_force_expanded = true;
        }
        else
        {
            state.sidebar_collapsed = true;
            state.sidebar_force_expanded = false;
        }
        state.repaint_requested = true;
    }
    if (brand_hover)
        ImGui::SetTooltip(l.sidebar_rail ? "Expand sidebar (S / Ctrl+B)"
                                         : "Collapse sidebar (S / Ctrl+B)");

    const float mark = 32.0f * m.layout_scale;
    const float expanded_mark_cx =
        logo_pos.x + m.space_1 * 0.5f + mark * 0.5f;
    const float collapsed_mark_cx = wp.x + l.sidebar_rail_w * 0.5f;
    const float mark_cx = mixf(collapsed_mark_cx, expanded_mark_cx, t);
    const ImVec2 m0(mark_cx - mark * 0.5f, logo_pos.y + (logo_h - mark) * 0.5f);
    const ImVec2 m1(m0.x + mark, m0.y + mark);
    {
        const std::string dir = p100_asset_dir();
        const char *file =
            light ? "/crossfade-mark-light-256.png" : "/crossfade-mark-dark-256.png";
        TextureInfo brand_tex = texture_local_file(dir + file);
        if (brand_tex.id == 0)
            brand_tex = texture_local_file(dir + "/fonts" + file);
        if (brand_hover)
        {
            const ImVec2 mc((m0.x + m1.x) * 0.5f, (m0.y + m1.y) * 0.5f);
            dl->AddCircleFilled(mc, mark * 0.64f, ui_accent_u32(0.14f), 28);
        }
        if (brand_tex.id != 0)
        {
            dl->AddImageRounded((ImTextureID)(intptr_t)brand_tex.id, m0, m1,
                                ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE,
                                mark * 0.24f);
        }
        else
        {
            dl->AddRectFilled(m0, m1, ui_accent_u32(1.0f), mark * 0.24f);
            ui_draw_icon(dl, UiIcon::Equalizer,
                         ImVec2((m0.x + m1.x) * 0.5f, (m0.y + m1.y) * 0.5f),
                         mark * 0.48f, ui_col(ui_c().on_accent), 1.6f);
        }
    }
    if (text_alpha > 0.01f)
    {
        const float slide = -6.0f * m.layout_scale * (1.0f - text_alpha);
        const float tx = m1.x + m.space_2 + 2.0f * m.layout_scale + slide;
        const float max_brand_w = std::max(0.0f, (wp.x + ws.x - pad) - tx);
        if (max_brand_w > 10.0f)
        {
            const float title_fs = 18.0f * m.text_scale;
            const float sub_fs = 10.2f * m.text_scale;
            const std::string brand_title =
                ui_ellipsize(g_ui_fonts.semibold, 18.0f, "Crossfade", max_brand_w);
            const std::string brand_sub =
                ui_ellipsize(g_ui_fonts.body, 10.2f, "music \xC2\xB7 made with love",
                             max_brand_w);
            const float title_line =
                g_ui_fonts.semibold->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, "Ag").y;
            const float sub_line =
                g_ui_fonts.body->CalcTextSizeA(sub_fs, FLT_MAX, 0.0f, "Ag").y;
            const float text_gap = 1.0f * m.layout_scale;
            const float block_h = title_line + text_gap + sub_line;
            const float ty = logo_pos.y + (logo_h - block_h) * 0.5f;
            dl->PushClipRect(ImVec2(wp.x, wp.y), ImVec2(wp.x + ws.x, wp.y + l.header_h),
                             true);
            dl->AddText(g_ui_fonts.semibold, title_fs, ImVec2(tx, ty),
                        ui_with_alpha(ui_text_u32(), text_alpha), brand_title.c_str());
            dl->AddText(g_ui_fonts.body, sub_fs,
                        ImVec2(tx, ty + title_line + text_gap),
                        ui_with_alpha(ui_text_dim_u32(), 0.95f * text_alpha),
                        brand_sub.c_str());
            dl->PopClipRect();
        }
    }

    // ---- Footer geometry (interpolated between expanded and rail states) ----
    const float bottom_y = wp.y + ws.y - m.space_3;
    const float exp_inner_w = std::max(0.0f, l.sidebar_expanded_w - pad * 2.0f);
    const float bottom_row_h = m.control_h;
    const float bottom_row_y = bottom_y - bottom_row_h;
    const float exp_theme_w = bottom_row_h;
    const float exp_settings_w =
        std::max(60.0f * m.layout_scale, exp_inner_w - exp_theme_w - m.space_2);
    const float exp_foot_x = wp.x + pad;
    const float rail_cx = wp.x + l.sidebar_rail_w * 0.5f;
    const float settings_x = mixf(rail_cx - bottom_row_h * 0.5f, exp_foot_x, t);
    const float settings_w = mixf(bottom_row_h, exp_settings_w, t);
    const float settings_cy = bottom_row_y + bottom_row_h * 0.5f;
    const float exp_theme_cx =
        exp_foot_x + exp_settings_w + m.space_2 + exp_theme_w * 0.5f;
    const float rail_theme_cy = settings_cy - bottom_row_h - m.space_2;
    const float theme_cx = mixf(rail_cx, exp_theme_cx, t);
    const float theme_cy = mixf(rail_theme_cy, settings_cy, t);

    const bool guest = backend_is_guest();
    const float guest_factor = guest ? text_alpha : 0.0f;
    const float guest_h = m.control_h * guest_factor;
    const float guest_reserve =
        guest && guest_factor > 0.01f ? guest_h + m.space_2 * guest_factor : 0.0f;
    const float footer_reserve =
        mixf(m.control_h * 2.0f + m.space_2, m.control_h + m.space_3, t) +
        m.space_4 + guest_reserve;

    const float content_top = wp.y + l.header_h + m.space_2;
    const float body_h =
        std::max(0.0f, (ws.y - (content_top - wp.y)) - footer_reserve);

    const bool collapsing = t < 0.999f;
    const bool show_separators = state.settings.classic_separators;
    ImGui::SetCursorScreenPos(ImVec2(wp.x + pad, content_top));
    ImGui::BeginChild("##sidebar_scroll", ImVec2(avail_w, body_h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                          (collapsing ? ImGuiWindowFlags_NoScrollWithMouse : 0));
    if (collapsing)
    {
        // While morphing, pin the rail content to the top for the current
        // frame too (not just the next ImGui Begin); a stale scrolled offset
        // during the width change leaves clipped rows and ghost playlist text.
        if (ImGuiWindow *sw = ImGui::GetCurrentWindow())
        {
            sw->Scroll.y = 0.0f;
            sw->ScrollTarget.y = 0.0f;
            ImGui::SetCursorPosY(0.0f);
        }
    }

    const float sidebar_x = wp.x;
    section_label("BROWSE", false, t, show_separators);
    nav_item(state, Tab::Home, UiIcon::Home, "Home", t, sidebar_x);
    nav_item(state, Tab::Downloads, UiIcon::Download, "Downloads", t, sidebar_x);
    nav_item(state, Tab::Radio, UiIcon::Radio, "Radio", t, sidebar_x);
    nav_item(state, Tab::Podcasts, UiIcon::Podcast, "Podcasts", t, sidebar_x);
    nav_item(state, Tab::Liked, UiIcon::Heart, "Liked", t, sidebar_x);
    nav_item(state, Tab::History, UiIcon::History, "History", t, sidebar_x);
    nav_item(state, Tab::Stats, UiIcon::Stats, "Stats", t, sidebar_x);
    nav_item(state, Tab::Party, UiIcon::Party, "Party", t, sidebar_x);
    nav_item(state, Tab::Studio, UiIcon::Studio, "Studio", t, sidebar_x);

    ImGui::Dummy(ImVec2(0.0f, m.space_3));
    section_label("LIBRARY", false, t, show_separators);
    nav_item(state, Tab::Albums, UiIcon::Album, "Albums", t, sidebar_x,
             state.current_tab == Tab::Album,
             state.current_tab == Tab::Album || state.current_tab == Tab::Albums);
    nav_item(state, Tab::Artists, UiIcon::Artist, "Artists", t, sidebar_x,
             state.current_tab == Tab::Artist,
             state.current_tab == Tab::Artist || state.current_tab == Tab::Artists);
    nav_item(state, Tab::Playlists, UiIcon::Playlist, "Playlists", t, sidebar_x);

    const float playlist_factor = sidebar_playlist_factor(t);
    if (playlist_factor > 0.01f)
    {
        if (!backend_is_guest() && !state.youtube_playlists.empty())
        {
            if (m.space_3 * playlist_factor > 0.5f)
                ImGui::Dummy(ImVec2(0.0f, m.space_3 * playlist_factor));
            section_label("YOUTUBE MUSIC", true, t, show_separators);
            for (int i = 0; i < (int)state.youtube_playlists.size(); ++i)
            {
                if (i >= 6)
                    break;
                sidebar_youtube_playlist(state, state.youtube_playlists[i], i, t);
            }
        }

        if (!state.playlists.empty())
        {
            if (m.space_2 * playlist_factor > 0.5f)
                ImGui::Dummy(ImVec2(0.0f, m.space_2 * playlist_factor));
            section_label("MY PLAYLISTS", true, t, show_separators);
            for (int i = 0; i < (int)state.playlists.size(); ++i)
            {
                if (i >= 8)
                    break;
                sidebar_playlist(state, state.playlists[i], i, t);
            }
        }
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_5 * t));

    if (state.settings.edge_fade_height > 0.5f && ImGui::GetScrollMaxY() > 1.0f)
    {
        ImDrawList *side_dl = ImGui::GetWindowDrawList();
        const ImVec2 swp = ImGui::GetWindowPos();
        const ImVec2 sws = ImGui::GetWindowSize();
        const float fade_h = std::min(
            ui_px(std::max(44.0f, state.settings.edge_fade_height)), sws.y * 0.16f);
        if (fade_h > 1.0f)
        {
            if (ImGui::GetScrollY() > 1.0f)
                ui_draw_vertical_fade(side_dl, ImVec2(swp.x, swp.y),
                                      ImVec2(swp.x + sws.x, swp.y + fade_h), true, 0.55f);
            ui_draw_vertical_fade(side_dl, ImVec2(swp.x, swp.y + sws.y - fade_h),
                                  ImVec2(swp.x + sws.x, swp.y + sws.y), false, 0.74f);
        }
    }
    ImGui::EndChild();

    // ---- Guest chip (folds away with the expanded layout) ----
    if (guest && guest_factor > 0.02f)
    {
        const float side_w = std::max(1.0f, ws.x - pad * 2.0f);
        const float gh = std::max(1.0f, guest_h);
        const float gx = wp.x + pad;
        const float gy = (bottom_y - bottom_row_h - m.space_2) - gh;
        ImGui::SetCursorScreenPos(ImVec2(gx, gy));
        ImGui::InvisibleButton("##sidebar_guest_chip", ImVec2(side_w, gh));
        const ui_kbd::ItemResult gkb = ui_kbd::item(m.radius_sm);
        const bool ghost_hov = ImGui::IsItemHovered() || gkb.focused;
        const bool ghost_clk = ImGui::IsItemClicked() || gkb.activated;
        if (ghost_hov)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImVec2 gp0(gx, gy);
        const ImVec2 gp1(gx + side_w, gy + gh);
        dl->PushClipRect(gp0, gp1, true);
        const float rounding = std::min(m.radius_sm, gh * 0.5f);
        dl->AddRectFilled(gp0, gp1,
                          ui_with_alpha(ui_overlay_u32(ghost_hov ? 0.085f : 0.045f),
                                        guest_factor), rounding);
        dl->AddRect(gp0, gp1,
                    ui_with_alpha(ui_border_u32(), 0.85f * guest_factor), rounding, 0,
                    1.0f);
        const float fs = 18.0f * m.text_scale;
        std::string label = ui_ellipsize(g_ui_fonts.medium, 18.0f,
                                         "Guest mode \xC2\xB7 Sign in",
                                         std::max(1.0f, side_w - m.space_4 * 2.0f));
        const ImVec2 ts =
            g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, label.c_str());
        const ImVec4 warm(0.95f, 0.72f, 0.35f, guest_factor);
        dl->AddText(g_ui_fonts.medium, fs,
                    ImVec2(gx + (side_w - ts.x) * 0.5f, gy + (gh - ts.y) * 0.5f),
                    ui_col(warm), label.c_str());
        dl->PopClipRect();
        if (ghost_clk)
        {
            state.settings_focus_auth = true;
            activate_tab(state, Tab::Settings);
            state.repaint_requested = true;
        }
    }

    // ---- Morphing footer: Settings (gear) + theme toggle ----
    {
        const bool set_active = state.current_tab == Tab::Settings;
        ImGui::SetCursorScreenPos(ImVec2(settings_x, bottom_row_y));
        ImGui::InvisibleButton("##sidebar_settings_btn",
                               ImVec2(std::max(1.0f, settings_w), bottom_row_h));
        const ui_kbd::ItemResult set_kb = ui_kbd::item(m.radius_sm);
        const bool set_hov = ImGui::IsItemHovered() || set_kb.focused;
        const bool set_clk = ImGui::IsItemClicked() || set_kb.activated;
        if (set_hov)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImVec2 s0(settings_x, bottom_row_y);
        const ImVec2 s1(settings_x + settings_w, bottom_row_y + bottom_row_h);
        if (set_active)
            dl->AddRectFilled(s0, s1, ui_accent_u32(0.13f), m.radius_sm);
        else if (set_hov)
            dl->AddRectFilled(s0, s1, ui_overlay_u32(0.055f), m.radius_sm);
        const float s_ico = 18.0f * m.layout_scale;
        const float exp_icon_cx = exp_foot_x + m.space_3 + s_ico * 0.5f;
        const float icon_cx = mixf(rail_cx, exp_icon_cx, t);
        const ImU32 scol = set_active ? ui_accent_text_u32()
                                      : (set_hov ? ui_text_u32() : ui_text_dim_u32());
        const ImU32 sicon_col =
            set_active ? ui_accent_text_u32()
                       : ui_with_alpha(ui_text_u32(), set_hov ? 0.92f : 0.75f);
        ui_draw_icon(dl, UiIcon::Settings,
                     ImVec2(icon_cx, bottom_row_y + bottom_row_h * 0.5f),
                     s_ico, sicon_col, 1.6f);
        if (text_alpha > 0.01f)
        {
            const float slide = -6.0f * m.layout_scale * (1.0f - text_alpha);
            const float tx =
                exp_foot_x + m.space_3 + s_ico + m.space_2 + 2.0f * m.layout_scale + slide;
            const float tw = std::max(0.0f, settings_x + settings_w - tx - m.space_2);
            if (tw > 8.0f)
            {
                const float sfs = 18.0f * m.text_scale;
                std::string label =
                    ui_ellipsize(g_ui_fonts.medium, 18.0f, "Settings", tw);
                const ImVec2 sts = g_ui_fonts.medium->CalcTextSizeA(
                    sfs, FLT_MAX, 0.0f, label.c_str());
                dl->AddText(g_ui_fonts.medium, sfs,
                            ImVec2(tx, bottom_row_y + (bottom_row_h - sts.y) * 0.5f),
                            ui_with_alpha(scol, text_alpha), label.c_str());
            }
        }
        if (set_clk)
            activate_tab(state, Tab::Settings);
        if (set_hov && t < 0.25f)
            ImGui::SetTooltip("Settings");
        if (backend_is_guest())
        {
            const float r = std::max(3.0f, 4.0f * m.layout_scale);
            const float dot_a = 1.0f - std::clamp((t - 0.15f) / 0.25f, 0.0f, 1.0f);
            if (dot_a > 0.01f)
            {
                const ImVec2 dc(icon_cx + s_ico * 0.52f, bottom_row_y + 4.0f * m.layout_scale);
                dl->AddCircleFilled(dc, r, ui_with_alpha(ui_accent_u32(1.0f), dot_a), 12);
            }
        }
        sidebar_theme_toggle(state, ImVec2(theme_cx, theme_cy), t);
    }

    ImGui::End();
}

static double s_suggest_edit_time = 0.0;
static bool s_suggest_pending = false;
static bool s_suggest_suppress = false;
static bool s_suggest_enter_consumed = false;
static int s_suggest_index = -1;

static void on_search_edit(AppState &state, bool commit)
{
    // Every draft gets its own generation so the prefetch worker for the
    // latest text wins. With "Search only on Enter" the results are parked
    // in the prefetch slot and the visible page stays put until commit.
    ++state.search_id;
    const bool dispatch_now = commit || !state.settings.search_on_enter;
    if (dispatch_now)
    {
        if (state.current_tab == Tab::Artists)
        {
            state.artist_search_active = state.search_buffer[0] != '\0';
            state.artist_search_loading = state.artist_search_active;
            std::atomic_store(&state.artist_search_results,
                              std::make_shared<const std::vector<ArtistSummary>>());
        }
    }
    else
    {
        // A fresh draft is not committed; a prefetch that finishes for it
        // must not replace the page on screen.
        state.search_promote_id.store(-1);
    }
    s_last_edit_time = ImGui::GetTime();
    s_pending_search = true;
    s_pending_commit = dispatch_now;
    s_suggest_edit_time = ImGui::GetTime();
    s_suggest_pending = true;
    s_suggest_suppress = false;
    s_suggest_index = -1;
}

// Enter commits the draft (when the option is on). If the matching background
// prefetch already finished, its page is swapped in immediately.
static void commit_search(AppState &state)
{
    s_suggest_pending = false;
    s_suggest_suppress = true;

    if (!state.settings.search_on_enter)
    {
        s_last_edit_time = 0.0;
        s_pending_search = true;
        s_pending_commit = true;
        return;
    }

    std::snprintf(state.search_buffer, sizeof(state.search_buffer), "%s",
                  state.search_draft);
    const int id = state.search_id.load();
    if (state.search_prefetch_id.load() == id)
    {
        std::atomic_store(&state.search_results,
                          std::atomic_load(&state.search_prefetch_results));
        std::atomic_store(&state.search_album_results,
                          std::atomic_load(&state.search_prefetch_album_results));
        std::atomic_store(&state.search_artist_results,
                          std::atomic_load(&state.search_prefetch_artist_results));
        std::atomic_store(&state.search_top,
                          std::atomic_load(&state.search_prefetch_top));
        // Consumed: do not let a second Enter reuse this page.
        state.search_prefetch_id.store(-1);
        std::atomic_store(&state.search_prefetch_results,
                          std::make_shared<const std::vector<Track>>());
        std::atomic_store(&state.search_prefetch_album_results,
                          std::make_shared<const std::vector<AlbumSummary>>());
        std::atomic_store(&state.search_prefetch_artist_results,
                          std::make_shared<const std::vector<ArtistSummary>>());
        std::atomic_store(&state.search_prefetch_top,
                          std::make_shared<const TopResult>());
        {
            std::lock_guard<std::mutex> lock(state.fetch_error_mutex);
            state.search_failed = false;
            state.search_error_msg.clear();
        }
        state.current_playlist_source = PlaylistSource::SEARCH;
        state.search_loading = false;
        state.search_promote_id.store(-1);
        s_pending_search = false;
        s_pending_commit = false;
        s_last_edit_time = 0.0;
    }
    else
    {
        // No prefetched page yet: let the in-flight request (if it is the
        // same generation) publish visibly, or queue one now.
        state.search_promote_id.store(id);
        state.search_loading = true;
        const bool same_in_flight = state.search_worker_active.load() &&
                                    state.search_worker_id.load() == id;
        s_pending_search = !same_in_flight;
        s_pending_commit = !same_in_flight;
        s_last_edit_time = 0.0;
    }
    state.repaint_requested = true;
}

// Typeahead has its own, shorter debounce than the full search: the dropdown
// should follow the typing, while the search itself waits for a real pause.
static void dispatch_suggestions(AppState &state)
{
    if (!s_suggest_pending || ImGui::GetTime() - s_suggest_edit_time < tunable("search.suggest_debounce_sec"))
        return;
    s_suggest_pending = false;
    const char *edit = search_edit_buffer(state);
    if (state.current_tab != Tab::Home || edit[0] == '\0')
        return;
    state.queued_search_suggest = edit;
    state.search_suggest_dirty = true;
    state.search_suggest_loading = true;
    ++state.search_suggest_id;
}

static void dispatch_search(AppState &state)
{
    if (!s_pending_search)
        return;
    const bool prefetch = state.settings.search_on_enter && !s_pending_commit;
    // Prefetch a little sooner than the visible search: by the time Enter is
    // pressed the page is usually already parked and ready to swap in.
    const double debounce = prefetch
                                ? std::min(0.35, (double)tunable("search.debounce_sec"))
                                : (double)tunable("search.debounce_sec");
    if ((ImGui::GetTime() - s_last_edit_time) < debounce)
        return;
    // Only the Home results are worth prefetching; artist and podcast
    // searches keep the visible page until Enter.
    if (prefetch && state.current_tab != Tab::Home)
        return;
    s_pending_search = false;
    s_pending_commit = false;
    const int current_id = state.search_id;
    const std::string query = prefetch ? std::string(search_edit_buffer(state))
                                       : std::string(state.search_buffer);
    if (prefetch && query.empty())
        return;

    if (state.current_tab == Tab::Home)
    {
        if (query.empty())
        {
            if (state.search_id == current_id)
            {
                std::atomic_store(&state.search_results,
                                  std::make_shared<const std::vector<Track>>());
                std::atomic_store(&state.search_album_results,
                                  std::make_shared<const std::vector<AlbumSummary>>());
                std::atomic_store(&state.search_artist_results,
                                  std::make_shared<const std::vector<ArtistSummary>>());
                std::atomic_store(&state.search_top,
                                  std::make_shared<const TopResult>());
                state.search_loading = false;
                state.search_category_dirty.store(0);
                state.current_playlist_source = PlaylistSource::HOME;
            }
        }
        else
        {
            // Only a committed query becomes a recent search; prefetches for
            // text the user is still editing do not.
            if (!prefetch)
            {
                auto it = std::find(state.search_recent.begin(), state.search_recent.end(), query);
                if (it != state.search_recent.end())
                    state.search_recent.erase(it);
                state.search_recent.insert(state.search_recent.begin(), query);
                if (state.search_recent.size() > (size_t)tunable_int("search.recent_max"))
                    state.search_recent.resize((size_t)tunable_int("search.recent_max"));
                save_search_recent(state.search_recent);
                state.search_loading = true;
                state.search_category_dirty.store(0);
            }

            // Keep the previous results and top card on screen until the new
            // ones land: clearing here made every pause while typing blank
            // the page for the whole round trip. The worker publishes local
            // and online rows together (merge_local_search_results).
            state.queued_search = query;
            state.queued_search_prefetch = prefetch;
            state.search_dirty = true;
        }
    }
    else if (state.current_tab == Tab::Podcasts)
    {
        std::lock_guard<std::recursive_mutex> lock(state.podcast_mutex);
        if (query.empty())
        {
            state.podcast_search_loading = false;
            state.podcast_search_dirty = false;
            std::atomic_store(&state.podcast_search_results,
                              std::make_shared<const std::vector<PodcastShow>>());
        }
        else
        {
            state.queued_podcast_search = query;
            state.podcast_search_dirty = true;
            state.podcast_search_loading = true;
            ++state.podcast_search_id;
        }
    }
    else if (state.current_tab == Tab::Artists)
    {
        if (query.empty())
        {
            state.artist_search_active = false;
            state.artist_search_loading = false;
            std::atomic_store(&state.artist_search_results,
                              std::make_shared<const std::vector<ArtistSummary>>());
        }
        else
        {
            state.queued_artist_search = query;
            state.artist_search_dirty = true;
            state.artist_search_active = true;
            state.artist_search_loading = true;
        }
    }
    else if (state.current_tab == Tab::Downloads ||
             state.current_tab == Tab::Liked ||
             state.current_tab == Tab::Playlists)
    {
        if (query.empty())
        {
            state.local_search_active = false;
            state.local_search_results.clear();
        }
        else
        {
            const std::vector<Track> *source = nullptr;
            if (state.current_tab == Tab::Downloads)
                source = &state.downloaded_tracks;
            else if (state.current_tab == Tab::Liked)
                source = &state.liked_tracks;
            else if (state.selected_playlist_index >= 0 &&
                     state.selected_playlist_index < (int)state.playlists.size())
                source = &state.playlists[state.selected_playlist_index].tracks;

            if (source)
            {
                state.local_search_results = filter_tracks_locally(*source, query);
                state.local_search_active = true;
                state.local_search_tab = state.current_tab;
            }
        }
    }
}

// Fixed-slot Back / Forward button: subtle 28px circular icon button with a
// faint translucent fill so it stays readable over dark/accent backdrops.
static bool header_nav_button(const char *id, UiIcon icon, ImVec2 pos, float size,
                              bool enabled, const char *tooltip)
{
    ImGui::SetCursorPos(pos);
    if (!enabled)
        ImGui::BeginDisabled();
    ImGui::PushID(id);
    ImGui::InvisibleButton("##nav", ImVec2(size, size));
    const ImVec2 nav_min = ImGui::GetItemRectMin();
    const ImVec2 nav_max = ImGui::GetItemRectMax();
    const ui_kbd::ItemResult kb = enabled ? ui_kbd::item(size * 0.5f)
                                          : ui_kbd::ItemResult{};
    const bool item_hovered = ImGui::IsItemHovered();
    const bool hovered = enabled && (item_hovered || kb.focused);
    const bool clicked = enabled && (ImGui::IsItemClicked() || kb.activated);
    ImGui::PopID();
    if (!enabled)
        ImGui::EndDisabled();

    const ImVec2 center((nav_min.x + nav_max.x) * 0.5f,
                        (nav_min.y + nav_max.y) * 0.5f);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float radius = size * 0.5f;
    const ImU32 bg = ui_overlay_u32(enabled ? (hovered ? 0.16f : 0.10f) : 0.04f);
    dl->AddCircleFilled(center, radius, bg, 28);
    dl->AddCircle(center, radius,
                  hovered ? ui_accent_u32(0.50f)
                          : ui_overlay_u32(enabled ? 0.10f : 0.045f),
                  28, 1.0f);
    const ImU32 col = !enabled
                          ? ui_with_alpha(ui_text_u32(), 0.40f)
                          : ui_with_alpha(ui_text_u32(), hovered ? 1.0f : 0.92f);
    const float icon_s = size * 0.48f;
    ui_draw_icon(dl, icon, center, icon_s, col, 1.7f);
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (enabled && item_hovered && tooltip && *tooltip)
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

// Compact circular icon-only Refresh button beside the Search pill.
static bool header_refresh_button(AppState &state, const ImVec2 &pos, float diameter)
{
    const UiMetrics &m = ui_m();
    const ImVec2 p0(pos.x, pos.y);
    const ImVec2 p1(p0.x + diameter, p0.y + diameter);
    const ImVec2 center((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);

    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##header_refresh", ImVec2(diameter, diameter));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    const bool clicked = ImGui::IsItemClicked();
    const bool busy = state.home_refreshing.load();
    if (hovered)
    {
        ImGui::SetMouseCursor(busy ? ImGuiMouseCursor_Arrow : ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Refresh");
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float radius = diameter * 0.5f;
    const float pulse = busy ? 0.5f + 0.5f * sinf((float)ImGui::GetTime() * 5.0f) : 0.0f;
    const ImU32 bg = busy ? ui_accent_u32(0.06f + 0.035f * pulse)
                          : (held ? ui_accent_u32(0.18f)
                                  : (hovered ? ui_accent_u32(0.10f)
                                             : ui_overlay_u32(0.06f)));
    dl->AddCircleFilled(center, radius, bg, 28);
    const ImU32 border = busy ? ui_accent_u32(0.34f + 0.22f * pulse)
                              : (hovered ? ui_accent_u32(0.55f)
                                         : ui_with_alpha(ui_border_u32(), 0.85f));
    dl->AddCircle(center, radius, border, 28, 1.0f);

    const float icon = 17.0f * m.layout_scale;
    const float spin = busy ? (float)ImGui::GetTime() * 4.5f : 0.0f;
    if (busy && ui_animations_enabled())
        ui_anim_request();
    const ImU32 icon_col = busy ? ui_accent_text_u32()
                                : (hovered ? ui_accent_text_u32() : ui_text_dim_u32());
    ui_draw_icon(dl, UiIcon::Refresh, center, icon, icon_col, 1.7f, spin);
    return clicked && !busy;
}

struct SuggestEntry
{
    int kind = 0; // 0 = recent/local query, 1 = YouTube query, 2 = music item
    std::string text;
    SearchSuggestionItem item;
};

static std::string suggest_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static void apply_search_suggestion(AppState &state, const SuggestEntry &entry)
{
    if (entry.kind == 2)
    {
        const SearchSuggestionItem &it = entry.item;
        if (it.kind == "song" || it.kind == "video")
        {
            Track t;
            t.id = it.id;
            t.title = it.title;
            t.artist = it.artist;
            t.album = it.album;
            t.thumbnail_url = it.thumbnail_url;
            ui_play_track(state, t, -1);
        }
        else if (it.kind == "album")
            open_album_view(state, it.id);
        else if (it.kind == "artist")
            open_artist_view(state, it.id, it.title);
    }
    else
    {
        ui_set_search(state, entry.text);
        s_last_edit_time = 0.0; // run this query now instead of debouncing
        s_pending_search = true;
        s_suggest_pending = false;
        ++state.search_suggest_id; // drop any in-flight suggestions
        state.search_suggest_loading = false;
        std::atomic_store(&state.search_suggestions,
                          std::make_shared<const SearchSuggestions>());
    }
    s_suggest_suppress = true;
    s_suggest_index = -1;
}

// Dropdown under the search field: local recents, YouTube query suggestions,
// and the songs/albums/artists YouTube recommends for the query. Rendered as
// a popup so it floats above the content and closes on an outside click.
// --- Search typeahead -------------------------------------------------
// The dropdown is a deferred overlay: prepared while the header is drawn
// (it needs the input's rect and this frame's key state) and rendered after
// every other window, which keeps it on top without the focus theft a popup
// causes. Clicking the search field must always leave the caret in the field.
static std::vector<SuggestEntry> s_suggest_entries;
static bool s_suggest_has_query = false;
static bool s_suggest_has_item = false;
static bool s_suggest_field_active = false;
static bool s_suggest_overlay_hovered = false;
static ImVec2 s_suggest_pos(0.0f, 0.0f);
static ImVec2 s_suggest_size(0.0f, 0.0f);
static float s_suggest_row_w = 0.0f;
static float s_suggest_view_h = 0.0f;

static void prepare_search_suggestions(AppState &state, ImVec2 field_min, ImVec2 field_max,
                                       bool search_active)
{
    s_suggest_enter_consumed = false;
    s_suggest_entries.clear();
    s_suggest_has_query = false;
    s_suggest_has_item = false;
    s_suggest_field_active = search_active;
    if (state.current_tab != Tab::Home)
        return;

    const UiMetrics &m = ui_m();
    const std::string query(search_edit_buffer(state));
    const std::string ql = suggest_lower(query);

    std::unordered_set<std::string> seen;
    if (query.empty())
    {
        for (const std::string &recent : state.search_recent)
        {
            if (s_suggest_entries.size() >= (size_t)tunable_int("search.suggest_songs"))
                break;
            s_suggest_entries.push_back({0, recent, {}});
        }
    }
    else
    {
        for (const std::string &recent : state.search_recent)
        {
            if (s_suggest_entries.size() >= (size_t)tunable_int("search.suggest_artists"))
                break;
            const std::string rl = suggest_lower(recent);
            if (rl == ql || rl.find(ql) == std::string::npos || !seen.insert(rl).second)
                continue;
            s_suggest_entries.push_back({0, recent, {}});
        }
        auto sugg = std::atomic_load(&state.search_suggestions);
        if (sugg)
        {
            for (const SearchSuggestionQuery &q : sugg->queries)
            {
                if (s_suggest_entries.size() >= (size_t)tunable_int("search.suggest_more"))
                    break;
                const std::string t = suggest_lower(q.text);
                if (t.empty() || !seen.insert(t).second)
                    continue;
                s_suggest_entries.push_back({q.history ? 0 : 1, q.text, {}});
            }
            for (const SearchSuggestionItem &it : sugg->items)
            {
                if (s_suggest_entries.size() >= (size_t)tunable_int("search.suggest_total"))
                    break;
                s_suggest_entries.push_back({2, {}, it});
            }
        }
    }

    const float pad = m.space_2;
    const float query_h = 34.0f * m.layout_scale;
    const float item_h = 54.0f * m.layout_scale;
    float content_h = 0.0f;
    for (const SuggestEntry &e : s_suggest_entries)
    {
        if (e.kind == 2)
        {
            content_h += item_h;
            s_suggest_has_item = true;
        }
        else
        {
            content_h += query_h;
            s_suggest_has_query = true;
        }
    }
    if (s_suggest_has_query && s_suggest_has_item)
        content_h += m.space_1 + 1.0f;
    if (state.search_suggest_loading.load() && s_suggest_entries.empty())
        content_h = query_h;
    s_suggest_view_h = std::min(content_h, (float)tunable_int("search.suggest_height") * m.layout_scale);
    const float width = std::max(300.0f * m.layout_scale, field_max.x - field_min.x);
    s_suggest_pos = ImVec2(field_min.x, field_max.y + 6.0f * m.layout_scale);
    s_suggest_size = ImVec2(width, s_suggest_view_h + pad * 2.0f);
    s_suggest_row_w = width - pad * 2.0f;

    const int n = (int)s_suggest_entries.size();
    if (search_active && n > 0)
    {
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
        {
            s_suggest_index = s_suggest_index + 1 >= n ? 0 : s_suggest_index + 1;
            ui_anim_request();
        }
        else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
            s_suggest_index = s_suggest_index <= 0 ? n - 1 : s_suggest_index - 1;
        else if (ImGui::IsKeyPressed(ImGuiKey_Escape))
        {
            s_suggest_suppress = true;
            s_suggest_index = -1;
        }
        else if ((ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) &&
                 s_suggest_index >= 0 && s_suggest_index < n)
        {
            s_suggest_enter_consumed = true;
            apply_search_suggestion(state, s_suggest_entries[s_suggest_index]);
        }
    }
}

// Home carries its own search field. The feed can legitimately be empty --
// guest mode, a failed refresh, or no recommendations yet -- and an empty page
// is the worst place to discover that search still works without an account.
// It writes the shared buffer and reuses the top bar's debounce, so typing
// here behaves exactly like typing in the header field.
void ui_home_search_field(AppState &state, float width)
{
    const UiMetrics &m = ui_m();
    const float avail = ImGui::GetContentRegionAvail().x;
    if (width <= 0.0f)
        width = std::min(avail, 620.0f * m.layout_scale);
    width = std::max(120.0f, std::min(width, avail));
    const float field_h = std::max(m.control_h, 46.0f * m.layout_scale);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(40.0f * m.layout_scale,
                               (field_h - ImGui::GetFontSize()) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radius_sm);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_c().frame_bg);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_c().frame_bg_hovered);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_c().frame_bg_active);
    // The border and the icon are drawn manually below so focus can tint them.
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ui_c().text_muted);
    ImGui::SetNextItemWidth(width);
    ImGui::SetNextItemAllowOverlap();
    if (state.focus_search_requested)
    {
        ImGui::SetKeyboardFocusHere();
        state.focus_search_requested = false;
    }
    const bool home_entered =
        ImGui::InputTextWithHint("##home_search", "Search songs, albums, artists",
                                 search_edit_buffer(state), 512,
                                 ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::IsItemEdited() && !home_entered)
        on_search_edit(state);
    const ui_kbd::ItemResult home_search_kb = ui_kbd::item(m.radius_sm);
    if (home_search_kb.activated)
        state.focus_search_requested = true;
    if (home_entered)
    {
        commit_search(state);
        if (ui_kbd::enabled())
        {
            ImGui::ClearActiveID();
            ui_kbd::request_default_focus();
        }
    }
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(2);

    const ImVec2 field_pos = ImGui::GetItemRectMin();
    const ImVec2 field_max = ImGui::GetItemRectMax();
    const bool active = ImGui::IsItemActive();
    state.search_editing = state.search_editing || active;
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRect(field_pos, field_max,
                (active || hovered) ? ui_accent_u32(0.45f) : ui_border_u32(),
                m.radius_sm, 0, 1.0f);
    ui_draw_icon(dl, UiIcon::Search,
                 ImVec2(field_pos.x + 15.0f * m.layout_scale,
                        (field_pos.y + field_max.y) * 0.5f),
                 16.0f * m.layout_scale,
                 (active || hovered) ? ui_accent_text_u32() : ui_text_muted_u32(), 1.5f);
    if (search_edit_buffer(state)[0])
    {
        const float cb_size = field_h * 0.82f;
        ImGui::SetCursorScreenPos(
            ImVec2(field_max.x - cb_size - 4.0f * m.layout_scale,
                   field_pos.y + (field_h - cb_size) * 0.5f));
        if (ui_icon_button("##home_clear_search", UiIcon::Close, cb_size, false, 0, "Clear"))
        {
            ui_reset_search(state);
            std::atomic_store(&state.search_results,
                              std::make_shared<const std::vector<Track>>());
            s_pending_search = false;
            s_last_edit_time = 0.0;
            state.current_playlist_source = PlaylistSource::HOME;
        }
    }
}

// Called once after every other window has been submitted, so the dropdown
// floats above the content without a popup's focus behaviour.
void draw_search_suggestions_overlay(AppState &state)
{
    if (s_suggest_entries.empty() || s_suggest_suppress)
    {
        s_suggest_overlay_hovered = false;
        return;
    }
    if (!s_suggest_field_active && !s_suggest_overlay_hovered)
        return;

    const UiMetrics &m = ui_m();
    const float pad = m.space_2;
    const float query_h = 34.0f * m.layout_scale;
    const float item_h = 54.0f * m.layout_scale;

    ImGui::SetNextWindowPos(s_suggest_pos);
    ImGui::SetNextWindowSize(s_suggest_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // The pane is painted below, on top of a soft shadow: a flat WindowBg
    // reads as a translucent rectangle floating over text, which looks muddy
    // without a real backdrop blur. Frosted tint + edge highlight matches the
    // hero band's glass treatment.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoCollapse;
    ImGui::Begin("##search_suggestions", nullptr, flags);
    // Keep the dropdown above the content and the header in ImGui's window
    // order without focusing it (focus would steal the caret from the search
    // field; plain submission order alone is not stable once other windows
    // are focused).
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    s_suggest_overlay_hovered = ImGui::IsWindowHovered(
        ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetWindowPos();
        const ImVec2 b(a.x + ImGui::GetWindowSize().x, a.y + ImGui::GetWindowSize().y);
        dl->PushClipRectFullScreen();
        for (int i = 4; i >= 1; --i)
        {
            const float grow = (float)i * 2.0f * m.layout_scale;
            dl->AddRectFilled(ImVec2(a.x - grow, a.y - grow * 0.4f + 5.0f),
                              ImVec2(b.x + grow, b.y + grow + 5.0f),
                              IM_COL32(0, 0, 0, 16), m.radius_md + grow);
        }
        dl->PopClipRect();
        ImVec4 bg = ui_c().surface;
        bg.w = 0.97f;
        const ImVec4 tint = ui_backdrop_tint();
        dl->AddRectFilled(a, b, ui_col(bg), m.radius_md);
        dl->AddRectFilled(a, b, ui_col(ImVec4(tint.x, tint.y, tint.z, 0.10f)), m.radius_md);
        if (state.settings.classic_separators)
            dl->AddLine(ImVec2(a.x + m.radius_md * 0.6f, a.y + 1.0f),
                        ImVec2(b.x - m.radius_md * 0.6f, a.y + 1.0f),
                        IM_COL32(255, 255, 255, 16), 1.0f);
        dl->AddRect(a, b, ui_col(ui_c().border), m.radius_md, 0, 1.0f);
    }

    const int n = (int)s_suggest_entries.size();
    if (n == 0)
    {
        ImGui::TextDisabled("Searching suggestions...");
    }
    else
    {
        ImGui::BeginChild("##suggest_list", ImVec2(0.0f, s_suggest_view_h), false,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 base = ImGui::GetCursorScreenPos();
        const float row_w = s_suggest_row_w;
        float y = base.y;
        bool separator_done = false;
        int apply_index = -1;

        for (int i = 0; i < n; ++i)
        {
            const SuggestEntry &e = s_suggest_entries[i];
            if (e.kind == 2 && s_suggest_has_query && !separator_done)
            {
                if (state.settings.classic_separators)
                {
                    dl->AddLine(ImVec2(base.x + m.space_1, y),
                                ImVec2(base.x + row_w - m.space_1, y),
                                ui_border_soft_u32(), 1.0f);
                    y += m.space_1 + 1.0f;
                }
                separator_done = true;
            }
            const float h = e.kind == 2 ? item_h : query_h;
            ImGui::PushID(i);
            ImGui::SetCursorScreenPos(ImVec2(base.x, y));
            ImGui::InvisibleButton("##suggestion", ImVec2(row_w, h));
            const bool hovered = ImGui::IsItemHovered();
            const bool clicked = ImGui::IsItemClicked();
            if (hovered)
            {
                s_suggest_index = i;
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            if (clicked)
                apply_index = i;

            const ImVec2 rmin(base.x, y);
            const ImVec2 rmax(base.x + row_w, y + h);
            if (s_suggest_index == i)
                dl->AddRectFilled(rmin, rmax, ui_accent_u32(0.12f), m.radius_sm);
            else if (hovered)
                dl->AddRectFilled(rmin, rmax, ui_overlay_u32(0.05f), m.radius_sm);

            if (e.kind == 2)
            {
                const float art = 36.0f * m.layout_scale;
                const ImVec2 amin(rmin.x + m.space_2, y + (h - art) * 0.5f);
                const ImVec2 amax(amin.x + art, amin.y + art);
                const UiIcon fallback = e.item.kind == "album" ? UiIcon::Album
                                        : e.item.kind == "artist" ? UiIcon::Artist
                                                                  : UiIcon::Play;
                ui_draw_cover(dl, e.item.thumbnail_url, amin, amax, m.radius_sm, 1.0f,
                              fallback, "search_suggest", false, true);
                const float tx = amax.x + m.space_3;
                const float tw = std::max(20.0f, rmax.x - tx - m.space_2);
                const std::string title =
                    ui_ellipsize(g_ui_fonts.medium, 17.0f, e.item.title, tw);
                const std::string sub =
                    ui_ellipsize(g_ui_fonts.body, 14.0f, e.item.subtitle, tw);
                const float title_fs = 17.0f * m.text_scale;
                const float sub_fs = 14.0f * m.text_scale;
                const float text_h = title_fs + (sub.empty() ? 0.0f : sub_fs + 2.0f);
                const float ty = y + (h - text_h) * 0.5f;
                dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(tx, ty),
                            ui_text_u32(), title.c_str());
                if (!sub.empty())
                    dl->AddText(g_ui_fonts.body, sub_fs,
                                ImVec2(tx, ty + title_fs + 2.0f),
                                ui_text_dim_u32(), sub.c_str());
            }
            else
            {
                ui_draw_icon(dl, e.kind == 0 ? UiIcon::History : UiIcon::Search,
                             ImVec2(rmin.x + m.space_2 + 8.0f * m.layout_scale,
                                    y + h * 0.5f),
                             15.0f * m.layout_scale, ui_text_muted_u32(), 1.5f);
                const float tx = rmin.x + m.space_2 + 26.0f * m.layout_scale;
                const float tw = std::max(20.0f, rmax.x - tx - m.space_2);
                const std::string text =
                    ui_ellipsize(g_ui_fonts.body, 16.5f, e.text, tw);
                const float fs = 16.5f * m.text_scale;
                dl->AddText(g_ui_fonts.body, fs, ImVec2(tx, y + (h - fs) * 0.5f),
                            ui_text_dim_u32(), text.c_str());
            }
            ImGui::PopID();
            y += h;
        }
        ImGui::EndChild();

        if (apply_index >= 0 && apply_index < n)
        {
            apply_search_suggestion(state, s_suggest_entries[apply_index]);
            s_suggest_overlay_hovered = false;
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(1);
    ImGui::PopStyleVar(3);
}

void draw_content_header(AppState &state)
{
    const AppLayout l = ui_compute_layout(state, ImGui::GetIO());
    const UiMetrics &m = ui_m();
    ScopedNoMinSize no_min_size;
    ImGui::SetNextWindowPos(l.header_pos);
    ImGui::SetNextWindowSize(l.header_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_backdrop_window_bg());
    ImGui::Begin("ContentHeader", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float header_h = l.header_h;

    // ---- Panel view switcher in the top-right slot ----
    const bool video_visible = state.video_active || state.video_page_alpha > 0.001f;
    const bool panel_docked = l.lyrics_open && l.lyrics_docked;
    const bool show_tabs = l.lyrics_open && (l.lyrics_docked || !video_visible);
    const float tray_w = show_tabs ? ui_right_panel_tabs_width() : 0.0f;
    const float tray_h = ui_right_panel_tabs_height();
    const float edge_pad = 16.0f * m.layout_scale;
    const float main_list_w =
        panel_docked ? std::max(0.0f, ws.x - l.lyrics_w - l.gap) : ws.x;
    float toolbar_right = edge_pad <= main_list_w ? main_list_w - edge_pad : 0.0f;
    if (l.lyrics_open)
    {
        // Match the darker scrim used by the right panel body so the top-right
        // tab slot and the content below read as one continuous surface.
        const ImU32 scrim = ui_theme_is_light() ? IM_COL32(0, 0, 0, 6)
                                                : IM_COL32(0, 0, 0, 34);
        if (panel_docked)
        {
            const float panel_x = ws.x - l.lyrics_w;
            dl->AddRectFilled(ImVec2(wp.x + panel_x, wp.y),
                              ImVec2(wp.x + ws.x, wp.y + header_h), scrim);
            if (state.settings.classic_separators)
                dl->AddLine(ImVec2(wp.x + panel_x, wp.y),
                            ImVec2(wp.x + panel_x, wp.y + header_h),
                            ui_overlay_u32(0.04f), 1.0f);
        }
        else if (!video_visible)
        {
            dl->AddRectFilled(wp, ImVec2(wp.x + ws.x, wp.y + header_h), scrim);
        }
    }
    if (show_tabs)
    {
        const float tray_y = (header_h - tray_h) * 0.5f;
        float tray_x;
        if (panel_docked)
        {
            const float panel_x = ws.x - l.lyrics_w;
            tray_x = panel_x + std::max(0.0f, (l.lyrics_w - tray_w) * 0.5f);
        }
        else
        {
            tray_x = std::max(0.0f, ws.x - edge_pad - tray_w);
            toolbar_right = std::min(toolbar_right, tray_x - m.space_4);
        }
        draw_right_panel_tabs(state, ImVec2(wp.x + tray_x, wp.y + tray_y));
    }

    // ---- Back / Forward: fixed left slot on every page ----
    const float nav_size = 28.0f * m.layout_scale;
    const float nav_gap = m.space_2;
    const float nav_y = (header_h - nav_size) * 0.5f;
    const float pad_left = 16.0f * m.layout_scale;
    const bool back_enabled = ui_can_go_back(state);
    const bool forward_enabled = ui_can_go_forward(state);
    if (header_nav_button("##back", UiIcon::ChevronLeft,
                          ImVec2(pad_left, nav_y), nav_size, back_enabled, "Back"))
        ui_go_back(state);
    if (header_nav_button("##forward", UiIcon::ChevronRight,
                          ImVec2(pad_left + nav_size + nav_gap, nav_y), nav_size,
                          forward_enabled, "Forward"))
        ui_go_forward(state);

    // ---- Search pill + circular Refresh inside the main column ----
    const float field_h = m.control_h;
    const float field_r = field_h * 0.5f;
    const float fy = (header_h - field_h) * 0.5f;
    const float nav_right = pad_left + nav_size * 2.0f + nav_gap;
    const float refresh_w = field_h;
    const float refresh_gap = m.space_2;
    const float safe_left = nav_right + m.space_4;
    const float max_group_w = std::max(0.0f, toolbar_right - safe_left);
    const float max_search_w =
        std::min(420.0f * m.layout_scale,
                 std::max(140.0f * m.layout_scale, main_list_w * 0.55f));
    const float search_w =
        std::max(0.0f,
                 std::min(max_search_w,
                          max_group_w - refresh_w - refresh_gap));
    const float group_w = search_w + refresh_gap + refresh_w;
    float group_x = main_list_w * 0.5f - group_w * 0.5f;
    if (group_x < safe_left)
        group_x = safe_left;
    if (group_x + group_w > toolbar_right)
        group_x = std::max(safe_left, toolbar_right - group_w);
    const float search_x = group_x;
    const float refresh_x = search_x + search_w + refresh_gap;
    const bool show_search = search_w >= 44.0f * m.layout_scale;

    state.search_editing = false;
    if (show_search)
    {
        ImGui::SetCursorPos(ImVec2(search_x, fy));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(36.0f * m.layout_scale,
                                   (field_h - ImGui::GetFontSize()) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, field_r);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_c().frame_bg);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_c().frame_bg_hovered);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_c().frame_bg_active);
        // Border is drawn manually below so it can animate to the accent on focus.
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, ui_c().text_muted);
        ImGui::SetNextItemWidth(search_w);
        // Let the clear button on the right receive clicks while the field is
        // focused; without this the active InputText swallows the first click.
        ImGui::SetNextItemAllowOverlap();
        if (state.focus_search_requested)
        {
            ImGui::SetKeyboardFocusHere();
            state.focus_search_requested = false;
        }
        const bool search_entered =
            ImGui::InputTextWithHint("##global_search", "Search music, artists...",
                                     search_edit_buffer(state), 512,
                                     ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::IsItemEdited() && !search_entered)
            on_search_edit(state);
        const ui_kbd::ItemResult search_kb = ui_kbd::item(field_r);
        if (search_kb.activated)
            state.focus_search_requested = true;
        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(2);

        const ImVec2 field_pos = ImGui::GetItemRectMin();
        const ImVec2 field_max = ImGui::GetItemRectMax();
        const bool search_active = ImGui::IsItemActive();
        state.search_editing = search_active;
        const bool search_hovered = ImGui::IsItemHovered();
        static float s_search_glow = 0.0f;
        const float glow_target = search_active ? 1.0f : (search_hovered ? 0.35f : 0.0f);
        s_search_glow = ui_anim_approach(s_search_glow, glow_target, 18.0f);
        if (std::fabs(s_search_glow - glow_target) < 0.002f)
            s_search_glow = glow_target;
        else
            ui_anim_request();

        dl = ImGui::GetWindowDrawList();
        if (s_search_glow > 0.01f)
        {
            dl->AddRect(ImVec2(field_pos.x - 1.5f, field_pos.y - 1.5f),
                        ImVec2(field_max.x + 1.5f, field_max.y + 1.5f),
                        ui_accent_u32(0.11f * s_search_glow), field_r + 1.5f, 0, 3.0f);
        }
        const bool light_hdr = ui_theme_is_light();
        const ImU32 border =
            s_search_glow > 0.01f
                ? ui_accent_u32(0.32f + 0.36f * s_search_glow)
                : ui_with_alpha(ui_border_u32(), light_hdr ? 0.82f : 0.78f);
        dl->AddRect(field_pos, field_max, border, field_r, 0, 1.0f);
        ui_draw_icon(dl, UiIcon::Search,
                     ImVec2(field_pos.x + 17.0f * m.layout_scale,
                            (field_pos.y + field_max.y) * 0.5f),
                     15.5f * m.layout_scale,
                     s_search_glow > 0.01f ? ui_accent_text_u32() : ui_text_muted_u32(),
                     1.5f);
        if (!search_active && !search_edit_buffer(state)[0] &&
            search_w > 220.0f * m.layout_scale)
        {
            // Minimalist "/" shortcut keycap badge tucked cleanly at the right
            const float ksz = 19.0f * m.layout_scale;
            const ImVec2 k0(field_max.x - ksz - 10.0f * m.layout_scale,
                            field_pos.y + (field_h - ksz) * 0.5f);
            const ImVec2 k1(k0.x + ksz, k0.y + ksz);
            dl->AddRectFilled(k0, k1, ui_overlay_u32(0.055f), 5.0f * m.layout_scale);
            dl->AddRect(k0, k1, ui_hairline_u32(), 5.0f * m.layout_scale, 0, 1.0f);
            const float kfs = 12.0f * m.text_scale;
            const ImVec2 kts = g_ui_fonts.medium->CalcTextSizeA(kfs, FLT_MAX, 0.0f, "/");
            dl->AddText(g_ui_fonts.medium, kfs,
                        ImVec2((k0.x + k1.x - kts.x) * 0.5f,
                               (k0.y + k1.y - kts.y) * 0.5f),
                        ui_text_muted_u32(), "/");
        }
        if (search_edit_buffer(state)[0])
        {
            const float cb_size = field_h * 0.82f;
            ImGui::SetCursorScreenPos(
                ImVec2(field_max.x - cb_size - 4.0f * m.layout_scale,
                       field_pos.y + (field_h - cb_size) * 0.5f));
            if (ui_icon_button("##clear_search", UiIcon::Close, cb_size, false, 0, "Clear"))
            {
                // Drop every bit of search state so Home falls straight back
                // to its feed. The input releases the active id on this click
                // thanks to SetNextItemAllowOverlap above.
                ui_reset_search(state);
                std::atomic_store(&state.search_results,
                                  std::make_shared<const std::vector<Track>>());
                s_pending_search = false;
                s_last_edit_time = 0.0;
                state.current_playlist_source = PlaylistSource::HOME;
            }
        }

        if (refresh_x > nav_right)
        {
            if (header_refresh_button(state, ImVec2(wp.x + refresh_x, wp.y + fy),
                                      refresh_w))
                state.refresh_requested = true;
        }

        prepare_search_suggestions(state, field_pos, field_max, search_active);
        // Enter with no highlighted suggestion dispatches the typed query
        // instead of waiting out the debounce (and closes the dropdown).
        if (search_entered)
        {
            if (!s_suggest_enter_consumed)
                commit_search(state);
            // Vim navigation: Enter commits and hands the cursor back to the
            // results, so typing a query never traps the keyboard in the
            // field. Plain mode keeps the old stay-focused behaviour.
            if (ui_kbd::enabled())
            {
                ImGui::ClearActiveID();
                ui_kbd::request_default_focus();
            }
        }
    }
    else if (refresh_x > nav_right)
    {
        if (header_refresh_button(state, ImVec2(wp.x + refresh_x, wp.y + fy),
                                  refresh_w))
            state.refresh_requested = true;
    }

    dispatch_search(state);
    dispatch_suggestions(state);
    ImGui::End();
}
