#include "ui_components.h"
#include "local_audio.h"
#include "ui.h"
#include "ui_kbd.h"
#include "ui_theme.h"
#include "ui_backdrop.h"
#include "imgui_internal.h"
#include "ytdlp.h"
#include "tasks.h"
#include "texture.h"
#include "writeback.h"
#include "ui_notify.h"
#include "bans.h"
#include "auto_sync.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unordered_map>

static float button_text_room(const char *label);

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// Per-row hover fade state, keyed by the row's ImGui id. Rows only exist
// while visible, so this stays small.
static std::unordered_map<ImGuiID, float> g_row_hover;

static std::string fmt_seconds(int total_sec)
{
    if (total_sec < 0)
        total_sec = 0;
    const int m = total_sec / 60;
    const int s = total_sec % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    return buf;
}

static void draw_art(ImDrawList *dl, const std::string &url, ImVec2 pmin, ImVec2 pmax,
                     float rounding, bool circular, float alpha = 1.0f)
{
    if (alpha <= 0.001f)
        return;

    // Draw the placeholder first: while a thumbnail is still loading (or
    // fading in) the tile keeps its shape and icon instead of flashing empty.
    const ImU32 bg = ui_with_alpha(ImGui::GetColorU32(ui_c().surface_hover), alpha);
    const ImU32 bd = ui_with_alpha(ui_border_u32(), alpha);
    const ImVec2 centre((pmin.x + pmax.x) * 0.5f, (pmin.y + pmax.y) * 0.5f);
    if (circular)
    {
        const float radius = (pmax.x - pmin.x) * 0.5f;
        dl->AddCircleFilled(centre, radius, bg, 48);
        dl->AddCircle(centre, radius, bd, 48, 1.0f);
    }
    else
    {
        dl->AddRectFilled(pmin, pmax, bg, rounding);
        dl->AddRect(pmin, pmax, bd, rounding, 0, 1.0f);
    }
    ui_draw_icon(dl, UiIcon::Album, centre, (pmax.x - pmin.x) * 0.34f,
                 ui_with_alpha(ui_text_muted_u32(), alpha), 1.4f);

    if (url.empty())
        return;

    TextureInfo ti = texture_info(url);
    if (!ti.id)
        return;

    const float fade = ui_anim_texture_alpha(url);
    const ImU32 tint = IM_COL32(255, 255, 255, (int)(255.0f * alpha * fade));
    if (tint == 0)
        return;

    float u0, v0, u1, v1;
    cover_uv(ti, pmax.x - pmin.x, pmax.y - pmin.y, u0, v0, u1, v1);
    dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, pmin, pmax,
                        ImVec2(u0, v0), ImVec2(u1, v1), tint,
                        circular ? (pmax.x - pmin.x) * 0.5f : rounding);
}

// A song started from the search results becomes a station seed: the search
// list is queued as the immediate fallback, and consume_search_radio() swaps
// Up Next for the station when this fetch lands.
static void start_search_station(AppState &state, const Track &track)
{
    if (track.id.empty() || is_local_track_id(track.id))
        return;
    const uint64_t token =
        state.search_radio_request.fetch_add(1, std::memory_order_relaxed) + 1;
    state.search_radio_seed_id = track.id;
    std::atomic_store(&state.search_radio_results,
                      std::shared_ptr<const std::vector<Track>>());
    state.search_radio_ready = false;
    state.search_radio_loading = true;
    tasks::spawn("search-radio", [&state, id = track.id, token]() {
        std::vector<Track> results;
        try
        {
            results = fetch_radio(id);
        }
        catch (...)
        {
        }
        if (token != state.search_radio_request.load(std::memory_order_relaxed))
            return;
        std::atomic_store(
            &state.search_radio_results,
            std::make_shared<const std::vector<Track>>(std::move(results)));
        state.search_radio_loading = false;
        state.search_radio_ready = true;
        state.repaint_requested = true;
    });
}

void ui_play_track(AppState &state, const Track &track, int index)
{
    std::string thumb_url = track.thumbnail_url;
    if (thumb_url.empty() && !track.id.empty() && !is_local_track_id(track.id))
        thumb_url = "https://img.youtube.com/vi/" + track.id + "/hqdefault.jpg";

    state.current_title = track.title;
    state.current_artist = track.artist;
    state.current_thumbnail_url = thumb_url;
    state.current_track_id = track.id;
    state.current_album_id = track.album_id;
    state.current_artist_id = track.artist_id;
    state.current_track_index = index;
    state.loading = true;
 
    if (state.current_tab == Tab::Home && strlen(state.search_buffer) > 0)
        state.current_playlist_source = PlaylistSource::SEARCH;
    else if (state.current_tab == Tab::Playlists && !state.playlists_youtube_id.empty())
        // The unified Playlists tab shows either a local playlist or a YouTube
        // playlist; playlist_source_for_tab() only knows the former. Pick the
        // source that matches the pane actually on screen, or get_playlist()
        // returns nullptr/wrong tracks and the queue rebuild drops the list
        // (endless radio then fills Up Next with a station for the song).
        state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
    else
        state.current_playlist_source = playlist_source_for_tab(state.current_tab);
    if (state.current_playlist_source == PlaylistSource::SEARCH)
        start_search_station(state, track);
    else
    {
        // A play from any other list cancels an in-flight search station; it
        // must not replace the queue if the same video id comes back later.
        state.search_radio_request.fetch_add(1, std::memory_order_relaxed);
        state.search_radio_seed_id.clear();
        state.search_radio_ready = false;
    }


    // The History tab displays a snapshot taken on tab entry, so its row
    // index can drift from the live history. Re-resolve the position so
    // auto-advance continues from the right row.
    if (state.current_playlist_source == PlaylistSource::HISTORY)
    {
        for (int i = 0; i < (int)state.playback_history.size(); ++i)
        {
            if (state.playback_history[i].id == track.id)
            {
                index = i;
                break;
            }
        }
    }

    state.current_track_index = index;
    state.queue_replace_from_source = true;
    state.queue_replace_index = index;
    state.queue_replace_id = track.id;

    state.pending_play_url = playable_track_url(track.id, track.url);
    state.current_track_url = track.url;
    state.pending_play_title = track.title;
    state.pending_play_artist = track.artist;
    state.pending_play_thumbnail_url = thumb_url;
    state.pending_play_duration_sec = track.duration_sec;
    state.pending_video_id = track.id;
    state.pending_video_url = playable_track_url(track.id, track.url);
    state.pending_manual_play = true;
    state.loading_seq.fetch_add(1, std::memory_order_relaxed);
}

void ui_selection_bar(AppState &state, const std::vector<Track> &visible, const char *context,
                      bool allow_like, bool allow_delete, int playlist_index,
                      std::vector<std::string> *deferred_deletes)
{
    if (state.selected_track_ids.empty())
        return;

    const UiMetrics &m = ui_m();
    std::vector<Track> picked;
    for (const auto &t : visible)
        if (state.selected_track_ids.count(t.id))
            picked.push_back(t);
    if (picked.empty())
    {
        state.selected_track_ids.clear();
        state.selection_anchor.clear();
        return;
    }

    ImGui::PushID(context);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ui_accent_u32(0.10f));
    const float h = m.control_h + m.space_2 * 2.0f;
    ImGui::BeginChild("##selection_bar", ImVec2(0.0f, h),
                      ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ui_c().text, "%d selected", (int)picked.size());

    auto clear_selection = [&]() {
        state.selected_track_ids.clear();
        state.selection_anchor.clear();
    };

    ImGui::SameLine();
    if (ui_ghost_button("Queue", ImVec2(0, m.control_h)))
    {
        for (const auto &t : picked)
            queue_add_end(state, t);
        clear_selection();
    }
    ImGui::SameLine();
    if (ui_ghost_button("Playlist", ImVec2(0, m.control_h)))
        ImGui::OpenPopup("##add_to_playlist");
    if (ImGui::BeginPopup("##add_to_playlist"))
    {
        if (state.playlists.empty())
            ImGui::TextDisabled("No playlists yet");
        for (int i = 0; i < (int)state.playlists.size(); ++i)
        {
            if (ImGui::MenuItem(state.playlists[i].name.c_str()))
            {
                for (const auto &t : picked)
                    state.playlists[i].tracks.push_back(t);
                save_playlist(state.playlists[i].name, state.playlists[i].tracks);
                wb_sync_playlist(state.playlists[i].name, state.playlists[i].tracks);
                clear_selection();
            }
        }
        ImGui::EndPopup();
    }

    if (allow_like)
    {
        const bool removing = context && std::strcmp(context, "liked") == 0;
        ImGui::SameLine();
        if (ui_ghost_button(removing ? "Unlike" : "Like", ImVec2(0, m.control_h)))
        {
            for (const auto &t : picked)
            {
                const bool liked = is_track_liked(state, t.id);
                if (removing ? liked : !liked)
                    toggle_like(state, t);
            }
            clear_selection();
        }
    }

    if (allow_delete)
    {
        ImGui::SameLine();
        if (ui_ghost_button("Delete", ImVec2(0, m.control_h)))
        {
            if (deferred_deletes)
            {
                // The list being iterated aliases state.downloaded_tracks;
                // deleting now would invalidate it mid-frame.
                for (const auto &t : picked)
                    deferred_deletes->push_back(t.id);
            }
            else
            {
                for (const auto &t : picked)
                    delete_downloaded_track(state, t.id);
            }
            clear_selection();
        }
    }

    if (playlist_index >= 0 && playlist_index < (int)state.playlists.size())
    {
        ImGui::SameLine();
        if (ui_ghost_button("Remove", ImVec2(0, m.control_h)))
        {
            auto &tracks = state.playlists[playlist_index].tracks;
            tracks.erase(std::remove_if(tracks.begin(), tracks.end(), [&](const Track &t) {
                return state.selected_track_ids.count(t.id) > 0;
            }), tracks.end());
            save_playlist(state.playlists[playlist_index].name, tracks);
            wb_sync_playlist(state.playlists[playlist_index].name, tracks);
            clear_selection();
        }
    }

    ImGui::SameLine();
    if (ui_ghost_button("Clear", ImVec2(0, m.control_h)))
        clear_selection();

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopID();
    ImGui::Dummy(ImVec2(0.0f, m.space_1));
}

// ---------------------------------------------------------------------------
// Context-menu row: icon + label with a rounded hover wash. ImGui's stock
// MenuItem can only show text, which is what made the track menu feel flat.
// ---------------------------------------------------------------------------
static float g_menu_alpha = 1.0f;
// Vim `a` on a focused row opens the context menu with the add-to-playlist
// picker already expanded.
static bool g_menu_add_to_playlist = false;
static bool menu_row(const char *label, UiIcon icon, bool danger = false,
                     bool chevron = false, bool active = false, bool enabled = true)
{
    const UiMetrics &m = ui_m();
    const float h = 32.0f * m.layout_scale;
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;

    ImGui::PushID(label);
    // EnableNav: these rows are drawn as InvisibleButtons, which ImGui
    // otherwise marks NoNav. Keyboard menus need them focusable.
    const bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h),
                                                ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    constexpr ImU32 k_danger = IM_COL32(226, 126, 126, 255);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 a = start, b(start.x + w, start.y + h);
    const float rounding = m.radius_sm;
    const float alpha = g_menu_alpha;
    if (enabled && hovered)
        dl->AddRectFilled(a, b,
                          danger ? ui_with_alpha(IM_COL32(232, 116, 116, 40), alpha)
                                 : ui_accent_u32(0.14f * alpha),
                          rounding);
    else if (active)
        dl->AddRectFilled(a, b, ui_accent_u32(0.075f * alpha), rounding);

    const float icon_sz = 15.5f * m.layout_scale;
    const float icon_gutter = m.space_3;
    const float icon_cx = a.x + icon_gutter + 7.75f * m.layout_scale;
    const ImU32 icon_col = ui_with_alpha(
        !enabled ? ui_text_muted_u32()
                 : (danger ? k_danger
                           : (active ? ui_accent_text_u32()
                                     : (hovered ? ui_text_u32() : ui_text_dim_u32()))),
        (!enabled ? 0.42f : (danger && !hovered ? 0.82f : 1.0f)) * alpha);
    ui_draw_icon(dl, icon, ImVec2(icon_cx, (a.y + b.y) * 0.5f), icon_sz, icon_col,
                 std::clamp(icon_sz * 0.102f, 1.35f, 1.8f));

    ImFont *font = g_ui_fonts.body;
    const float fs = 15.0f * m.text_scale;
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
    const float text_x = a.x + icon_gutter + icon_sz + m.space_2 + 1.0f * m.layout_scale;
    const float text_room = b.x - m.space_3 - (chevron ? 18.0f * m.layout_scale : 0.0f) - text_x;
    const std::string shown = ui_ellipsize(font, fs, label, std::max(1.0f, text_room));
    const ImU32 col =
        !enabled
            ? ui_with_alpha(ui_text_muted_u32(), 0.42f * alpha)
            : (danger ? ui_with_alpha(k_danger, (hovered ? 1.0f : 0.82f) * alpha)
                      : ui_with_alpha(active ? ui_accent_text_u32()
                                             : (hovered ? ui_text_u32() : ui_text_dim_u32()),
                                      alpha));
    dl->AddText(font, fs, ImVec2(text_x, a.y + (h - ts.y) * 0.5f), col, shown.c_str());
    if (chevron)
        ui_draw_icon(dl, UiIcon::ChevronRight,
                     ImVec2(b.x - m.space_3 - 5.0f * m.layout_scale, (a.y + b.y) * 0.5f),
                     12.0f * m.layout_scale,
                     ui_with_alpha(enabled && hovered ? ui_text_u32() : ui_text_muted_u32(),
                                   (enabled ? 1.0f : 0.42f) * alpha),
                     1.6f);
    return clicked && enabled;
}

bool ui_menu_row(const char *label, UiIcon icon, bool danger, bool chevron,
                 bool active)
{
    return menu_row(label, icon, danger, chevron, active);
}

// Minimal overlay scrollbar drawn inside the glass body (the stock bar hugs the
// window edge and pokes out of the rounded corners).
static void menu_scrollbar(float alpha){
    const float max_scroll = ImGui::GetScrollMaxY();
    if (max_scroll <= 0.5f)
        return;
    const UiMetrics &m = ui_m();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float inset = m.space_1 + 2.0f * m.layout_scale;
    const float bar_w = 4.0f * m.layout_scale;
    const float pad_top = m.space_3 + 2.0f * m.layout_scale;
    const float top = wp.y + inset + pad_top;
    const float track_h = ws.y - (inset + pad_top) * 2.0f;
    if (track_h <= bar_w * 3.0f)
        return;
    const float visible = std::max(1.0f, ws.y - 2.0f * m.space_3);
    const float grab = std::max(30.0f * m.layout_scale,
                                track_h * visible / (visible + max_scroll));
    const float t = ImGui::GetScrollY() / max_scroll;
    const float y = top + (track_h - grab) * std::min(1.0f, std::max(0.0f, t));
    // Fade the grab in while scrolling so it never competes with the items.
    const float wheel = std::min(1.0f, std::fabs(ImGui::GetIO().MouseWheel) * 1.5f);
    const float a = (0.26f + 0.22f * wheel) * alpha;
    dl->AddRectFilled(ImVec2(wp.x + ws.x - inset - bar_w, y),
                      ImVec2(wp.x + ws.x - inset, y + grab),
                      ui_overlay_u32(a), bar_w * 0.5f);
}

// ---- Bans (filters) ------------------------------------------------------
// One entry in the track menu can hide an artist or this exact song. Both go
// through bans_apply_to_state() so the rows disappear immediately and the
// queue/feed snapshots are refiltered.
static void ban_artist_action(AppState &state, const std::string &artist_id,
                              const std::string &name)
{
    bool added = false;
    bans_add_artist(artist_id, name, &added);
    if (!added)
    {
        ui_notify(UiNotifyType::Info, "Already banned",
                  name.empty() ? "That artist is already hidden."
                               : name + " is already hidden.",
                  3.5f);
        return;
    }
    bans_apply_to_state(state);
    ui_notify(UiNotifyType::Info, "Artist banned",
              (name.empty() ? std::string("The artist") : name) +
                  " is now hidden from feeds, search and the queue.",
              7.0f, "Undo", &bans_undo_toast_action);
}

static void ban_track_action(AppState &state, const Track &track)
{
    bool added = false;
    bans_add_track(track, &added);
    if (!added)
    {
        ui_notify(UiNotifyType::Info, "Already banned",
                  "This song is already hidden.", 3.5f);
        return;
    }
    bans_apply_to_state(state);
    ui_notify(UiNotifyType::Info, "Song banned",
              (track.title.empty() ? std::string("This song") : track.title) +
                  " will no longer appear.",
              7.0f, "Undo", &bans_undo_toast_action);
}

static void menu_paint_panel(ImDrawList *dl, ImVec2 p0, ImVec2 p1, float rounding,
                             const ImVec4 &surface, const ImVec4 &border, float alpha)
{
    if (!dl || alpha <= 0.001f || p1.x <= p0.x + 0.5f || p1.y <= p0.y + 0.5f)
        return;
    const float ls = ui_m().layout_scale;
    dl->PushClipRectFullScreen();
    // Layered soft shadow behind the solid elevated surface.
    for (int i = 4; i >= 1; --i)
    {
        const float grow = (float)i * 2.4f * ls;
        dl->AddRectFilled(ImVec2(p0.x - grow, p0.y - grow + 3.0f * ls),
                          ImVec2(p1.x + grow, p1.y + grow + 4.0f * ls),
                          IM_COL32(0, 0, 0, (int)(255.0f * 0.050f * alpha)),
                          rounding + grow);
    }
    dl->AddRectFilled(p0, p1, ui_with_alpha(ui_col(surface), alpha), rounding);
    dl->AddRect(p0, p1, ui_with_alpha(ui_col(border), alpha), rounding, 0, 1.0f);
    dl->PopClipRect();
}

void ui_track_context_menu(AppState &state, const Track &track, bool allow_delete,
                           bool show_download, bool *download_requested,
                           bool *download_remove, bool *delete_requested)
{
    // Only the popup that actually belongs to this row/button should run.
    // The helper is called from every row in a loop, so this also keeps the
    // stored anchor/position from being disturbed by inactive rows.
    const ImGuiID menu_key = ImGui::GetID("TrackContextMenu");
    const bool open_for_this = ImGui::IsPopupOpen("TrackContextMenu");
    static ImGuiID s_popup_key = 0;
    static int s_last_open_frame = -1000;
    static bool s_has_pos = false;
    static ImVec2 s_anchor(0.0f, 0.0f);
    static ImVec2 s_pos(0.0f, 0.0f);
    static ImVec2 s_size(0.0f, 0.0f);
    if (!open_for_this)
    {
        if (s_popup_key == menu_key &&
            s_last_open_frame < ImGui::GetFrameCount() - 1)
        {
            s_popup_key = 0;
            s_has_pos = false;
        }
        return;
    }
    const int frame = ImGui::GetFrameCount();
    if (s_popup_key != menu_key || s_last_open_frame != frame - 1)
    {
        s_popup_key = menu_key;
        s_has_pos = false;
    }
    s_last_open_frame = frame;

    const UiMetrics &m = ui_m();
    const ImGuiIO &io = ImGui::GetIO();
    const bool local = track.id.rfind("local:", 0) == 0;
    const bool liked = is_track_liked(state, track.id);
    const bool cached = !local && !track.id.empty() &&
                        !find_cached_audio_path(track.id).empty();
    const bool video_cached = !local && !track.id.empty() &&
                              !find_cached_video_path(track.id).empty();
    const bool in_downloads = state.current_tab == Tab::Downloads;
    const bool podcast_style = show_download;
    const bool in_queue =
        !track.id.empty() &&
        std::any_of(state.play_queue.begin(), state.play_queue.end(),
                    [&](const Track &t) { return t.id == track.id; });
    const std::vector<std::string> artists =
        local ? std::vector<std::string>{} : bans_split_artists(track.artist);
    const bool can_remove_from_playlist =
        state.current_tab == Tab::Playlists && state.selected_playlist_index >= 0 &&
        state.selected_playlist_index < (int)state.playlists.size();
    const bool remove_audio = !local && !track.id.empty() && cached &&
                              !(in_downloads && allow_delete);
    const bool remove_video = !local && !track.id.empty() && video_cached &&
                              !podcast_style;
    const bool has_youtube = !local && !track.id.empty();
    const bool show_save_artist = !track.artist_id.empty();
    const bool show_save_album = !track.album_id.empty();
    const bool show_sync_lyrics = !track.id.empty();
    const bool show_download_audio = !local && !track.id.empty() && !cached;
    const bool show_download_video =
        !local && !track.id.empty() && !podcast_style && !video_cached;
    const bool has_danger = !local || remove_audio || remove_video ||
                            can_remove_from_playlist || allow_delete;

    // Viewport & player-bar safe clamping. Keep the menu in the usable app
    // window and never over the fixed bottom player bar.
    const float pad = m.space_3;
    const float body_line = 26.0f * m.text_scale;
    float bottom_h = std::max(m.bottom_h,
                              std::max(m.row_art + m.space_4 * 1.6f,
                                       body_line * 2.0f + m.space_3 * 2.0f));
    bottom_h = std::min(bottom_h, io.DisplaySize.y * 0.28f);
    const float bottom_safe_h = bottom_h + 8.0f * m.layout_scale;
    const float avail_w = std::max(120.0f, io.DisplaySize.x - pad * 2.0f);
    const float menu_w =
        std::min(avail_w, std::clamp(250.0f * m.layout_scale, 220.0f, 260.0f));
    const float submenu_w =
        std::min(avail_w, std::max(220.0f, menu_w - 8.0f * m.layout_scale));
    const float max_h = std::max(70.0f, io.DisplaySize.y - bottom_safe_h - pad);

    auto clamp_menu_pos = [&](ImVec2 anchor, ImVec2 size) {
        const float left = pad;
        const float right = io.DisplaySize.x - pad;
        const float top = pad;
        const float bottom = io.DisplaySize.y - bottom_safe_h;
        const float sx = std::min(size.x, std::max(1.0f, right - left));
        const float sy = std::min(size.y, std::max(1.0f, bottom - top));
        float x = anchor.x;
        if (x + sx > right)
            x = anchor.x - sx;
        x = std::clamp(x, left, std::max(left, right - sx));
        float y = anchor.y;
        if (y + sy > bottom)
            y = anchor.y - sy;
        y = std::clamp(y, top, std::max(top, bottom - sy));
        return ImVec2(std::floor(x), std::floor(y));
    };

    int playback_rows = 2 + (in_queue ? 1 : 0) + (local ? 0 : 2);
    int library_rows = 2 + (show_save_artist ? 1 : 0) + (show_save_album ? 1 : 0) +
                       (show_sync_lyrics ? 1 : 0) +
                       (show_download_audio ? 1 : 0) +
                       (show_download_video ? 1 : 0);
    int browse_rows = 1; // Song info
    if (!local && (!track.artist_id.empty() || !track.id.empty()))
        ++browse_rows;
    if (!local && (!track.album_id.empty() || !track.album.empty() ||
                   !track.id.empty()))
        ++browse_rows;
    const int external_rows = has_youtube ? 1 : 0;
    int danger_rows = 0;
    if (!local)
        danger_rows += 2;
    if (remove_audio)
        ++danger_rows;
    if (remove_video)
        ++danger_rows;
    if (can_remove_from_playlist)
        ++danger_rows;
    if (allow_delete)
        ++danger_rows;
    const int dividers = 3 + (external_rows > 0 ? 1 : 0) +
                         (danger_rows > 0 ? 1 : 0);

    const float pad_x = m.space_3;
    const float pad_y = m.space_2;
    const float row_step = 32.0f * m.layout_scale + 2.0f * m.layout_scale;
    const float title_fs = 17.0f * m.text_scale;
    const float artist_fs = 13.5f * m.text_scale;
    const float title_line = title_fs * 1.22f;
    const float artist_line = artist_fs * 1.24f;
    const float header_h =
        std::max(32.0f * m.layout_scale,
                 title_line + 2.0f * m.layout_scale + artist_line);
    const float divider_h = (4.0f + 1.0f + 4.0f) * m.layout_scale +
                             2.0f * m.layout_scale;
    float est_h = pad_y * 2.0f + header_h + (float)dividers * divider_h +
                  (float)(playback_rows + library_rows + browse_rows +
                          external_rows + danger_rows) *
                      row_step;
    est_h = std::min(est_h, max_h);

    if (!s_has_pos)
    {
        s_anchor = ImGui::IsMousePosValid(&io.MousePos) ? io.MousePos
                                                        : ImGui::GetCursorScreenPos();
        s_size = ImVec2(menu_w, est_h);
        s_pos = clamp_menu_pos(s_anchor, s_size);
        s_has_pos = true;
    }
    else
    {
        s_pos = clamp_menu_pos(s_anchor,
                               ImVec2(menu_w, s_size.y > 1.0f ? s_size.y : est_h));
    }
    ImGui::SetNextWindowPos(s_pos, ImGuiCond_Always);

    // Open animation: short ease-out fade only. Scaling popup geometry made
    // the menu look like it slid in from one edge; a plain fade keeps the
    // anchor rock steady. First frame is fully transparent, so the measured
    // exact clamp below never flashes.
    static double s_open_time = -1.0;
    const double now = ImGui::GetTime();
    float anim = 1.0f;
    if (ui_animations_enabled() && s_open_time >= 0.0)
    {
        anim = (float)std::min(1.0, (now - s_open_time) / ui_anim_duration(0.16f));
        if (anim < 1.0f)
            ui_anim_request();
    }
    const float ease = 1.0f - std::exp2(-10.0f * std::max(0.0f, std::min(1.0f, anim)));
    g_menu_alpha = ease;

    const bool light = ui_theme_is_light();
    ImVec4 surface = light ? ui_c().surface : ui_c().surface;
    if (!light)
    {
        surface.x = std::min(1.0f, surface.x + 0.018f);
        surface.y = std::min(1.0f, surface.y + 0.018f);
        surface.z = std::min(1.0f, surface.z + 0.022f);
    }
    surface.w = 1.0f;
    const ImVec4 border = light ? ui_c().border : ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
    const float panel_rounding = m.radius_md;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(0.0f, 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(m.space_3, m.space_1 + 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, panel_rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * m.layout_scale);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ui_overlay_vec4(0.22f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ui_overlay_vec4(0.32f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ui_overlay_vec4(0.42f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(menu_w, 0.0f),
                                        ImVec2(menu_w, max_h));
    if (!ImGui::BeginPopup("TrackContextMenu", ImGuiWindowFlags_NoBackground))
    {
        g_menu_alpha = 1.0f;
        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(6);
        return;
    }
    if (ImGui::IsWindowAppearing())
    {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        s_open_time = now;
        g_menu_alpha = ui_animations_enabled() ? 0.0f : 1.0f;
        if (ui_animations_enabled())
            ui_anim_request();
    }
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, g_menu_alpha);

    auto leave_immersive = [&]() {
        if (state.lyrics_immersive)
            state.lyrics_immersive = false;
    };

    ImDrawList *menu_dl = ImGui::GetWindowDrawList();
    menu_dl->ChannelsSplit(2);
    menu_dl->ChannelsSetCurrent(1);

    // Compact header: 32px thumbnail + bold truncated title + dim artist.
    {
        const float art = 32.0f * m.layout_scale;
        const ImVec2 hpos = ImGui::GetCursorScreenPos();
        const float hw = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const std::string title_src =
            track.title.empty() ? std::string("Unknown Title") : track.title;
        const std::string artist_src =
            track.artist.empty() ? std::string("Unknown Artist") : track.artist;
        const float text_x = hpos.x + art + m.space_2;
        const float text_w = std::max(1.0f, hw - art - m.space_2);
        const std::string title_draw =
            ui_ellipsize(g_ui_fonts.medium, 17.0f, title_src, text_w);
        const std::string artist_draw =
            ui_ellipsize(g_ui_fonts.body, 13.5f, artist_src, text_w);
        const float t_line =
            g_ui_fonts.medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, "Ag").y;
        const float a_line =
            g_ui_fonts.body->CalcTextSizeA(artist_fs, FLT_MAX, 0.0f, "Ag").y;
        const float line_gap = 2.0f * m.layout_scale;
        const float block_h = t_line + line_gap + a_line;
        const float hdr_h = std::max(art, block_h);
        const float art_y = hpos.y + (hdr_h - art) * 0.5f;
        draw_art(menu_dl, track.thumbnail_url, ImVec2(hpos.x, art_y),
                 ImVec2(hpos.x + art, art_y + art), m.radius_sm, false, g_menu_alpha);
        const float text_y = hpos.y + (hdr_h - block_h) * 0.5f;
        menu_dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(text_x, text_y),
                         ui_with_alpha(ui_text_u32(), g_menu_alpha),
                         title_draw.c_str());
        menu_dl->AddText(g_ui_fonts.body, artist_fs,
                         ImVec2(text_x, text_y + t_line + line_gap),
                         ui_with_alpha(ui_text_dim_u32(), g_menu_alpha),
                         artist_draw.c_str());
        ImGui::Dummy(ImVec2(hw, hdr_h));
    }

    auto menu_divider = [&]() {
        const float gap = 4.0f * m.layout_scale;
        const float w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        ImGui::Dummy(ImVec2(0.0f, gap));
        const ImVec2 lp = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(0.0f, 1.0f));
        ImGui::GetWindowDrawList()->AddLine(
            ImVec2(lp.x, lp.y + 0.5f), ImVec2(lp.x + w, lp.y + 0.5f),
            ui_with_alpha(ui_border_u32(), 0.55f * g_menu_alpha), 1.0f);
        ImGui::Dummy(ImVec2(0.0f, gap));
    };

    auto submenu_end = [&]() {
        const ImVec2 pw = ImGui::GetWindowPos();
        const ImVec2 sw = ImGui::GetWindowSize();
        return ImVec2(pw.x + sw.x, pw.y + sw.y);
    };

    static float s_add_submenu_h = 0.0f;
    static float s_yt_submenu_h = 0.0f;
    static float s_ban_submenu_h = 0.0f;
    static float s_sync_submenu_h = 0.0f;
    auto place_submenu = [&](ImVec2 trigger_min, float &stored_h) {
        const ImVec2 pp = ImGui::GetWindowPos();
        const ImVec2 ps = ImGui::GetWindowSize();
        const float gap = 4.0f * m.layout_scale;
        const float right_limit = io.DisplaySize.x - pad;
        const float bottom_limit = io.DisplaySize.y - bottom_safe_h;
        float sx = pp.x + ps.x + gap;
        if (sx + submenu_w > right_limit)
        {
            const float left_x = pp.x - submenu_w - gap;
            if (left_x >= pad)
                sx = left_x;
            else
            {
                const float room_right = right_limit - (pp.x + ps.x);
                const float room_left = pp.x;
                sx = room_right >= room_left ? std::max(pad, right_limit - submenu_w)
                                             : pad;
            }
        }
        float sy = trigger_min.y;
        float avail_h = std::max(90.0f, bottom_limit - sy);
        if (stored_h > avail_h)
        {
            sy = std::max(pad, bottom_limit - stored_h);
            avail_h = std::max(90.0f, bottom_limit - sy);
        }
        ImGui::SetNextWindowPos(ImVec2(std::floor(sx), std::floor(sy)),
                                ImGuiCond_Always);
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(submenu_w, 0.0f),
            ImVec2(submenu_w, std::min(avail_h, max_h)));
    };

    menu_divider();

    // ---- Group 1: Playback ----
    if (menu_row("Play next", UiIcon::MoveTop))
    {
        if (queue_add_next(state, track))
            ui_notify(UiNotifyType::Success, "Play next",
                      track.title.empty() ? "Added to the queue."
                                          : track.title + " will play next.",
                      3.0f);
        else
            ui_notify(UiNotifyType::Info, "Already in queue",
                      track.title.empty() ? "This song is already in the queue."
                                          : track.title + " is already in the queue.",
                      3.0f);
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsWindowAppearing() && ui_kbd::enabled())
        ImGui::SetItemDefaultFocus();
    if (menu_row("Add to queue", UiIcon::QueueAdd))
    {
        if (queue_add_end(state, track))
            ui_notify(UiNotifyType::Success, "Added to queue",
                      track.title.empty() ? "Added to the queue."
                                          : track.title + " added to the queue.",
                      3.0f);
        else
            ui_notify(UiNotifyType::Info, "Already in queue",
                      track.title.empty() ? "This song is already in the queue."
                                          : track.title + " is already in the queue.",
                      3.0f);
        ImGui::CloseCurrentPopup();
    }
    if (in_queue && menu_row("Remove from queue", UiIcon::Close))
    {
        auto qit = std::find_if(state.play_queue.begin(), state.play_queue.end(),
                                [&](const Track &t) { return t.id == track.id; });
        if (qit != state.play_queue.end())
        {
            queue_remove_at(state, (int)(qit - state.play_queue.begin()));
            ui_notify(UiNotifyType::Success, "Removed from queue",
                      track.title.empty() ? "Removed from the queue."
                                          : track.title + " removed from the queue.",
                      3.0f);
        }
        ImGui::CloseCurrentPopup();
    }
    if (!local && menu_row("Start Radio", UiIcon::Radio))
    {
        leave_immersive();
        start_radio_from_track(state, track);
        ImGui::CloseCurrentPopup();
    }
    if (!local)
    {
        if (track.id == state.current_track_id)
        {
            if (menu_row(state.video_active ? "Back to audio" : "Watch video",
                         UiIcon::Video, false, false, state.video_active))
            {
                leave_immersive();
                state.video_toggle_requested = true;
                ImGui::CloseCurrentPopup();
            }
        }
        else if (menu_row("Watch video", UiIcon::Video))
        {
            leave_immersive();
            state.video_open_on_start = true;
            ui_play_track(state, track, -1);
            ImGui::CloseCurrentPopup();
        }
    }

    menu_divider();

    // ---- Group 2: Library ----
    if (menu_row(liked ? "Unlike" : "Like", UiIcon::Heart, false, false, liked))
        toggle_like(state, track);

    if (show_sync_lyrics)
    {
        const ImVec2 sync_trigger = ImGui::GetCursorScreenPos();
        if (menu_row("Sync lyrics", UiIcon::Lyrics, false, true))
            ImGui::OpenPopup("##sync_lyrics");
        place_submenu(sync_trigger, s_sync_submenu_h);
        if (ImGui::BeginPopup("##sync_lyrics"))
        {
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
            ImDrawList *sub_dl = ImGui::GetWindowDrawList();
            sub_dl->ChannelsSplit(2);
            sub_dl->ChannelsSetCurrent(1);
            const bool busy = autosync::is_busy_for(track.id);
            const bool have_result = autosync::has_result(track.id);
            const bool applied = autosync::is_applied(track.id);
            const bool cached_hit = autosync::was_cached_hit(track.id);
            const bool compiled = autosync::onnx_compiled();
            const bool has_local = autosync::can_auto_sync(track);
            const std::string err = autosync::error_for(track.id);
            if (busy)
            {
                const int pct =
                    std::clamp(autosync::progress_percent(track.id), 0, 100);
                char line[48];
                std::snprintf(line, sizeof(line), "Syncing %d%%", pct);
                menu_row(line, UiIcon::Refresh, false, false, false, false);
                if (menu_row("Cancel sync", UiIcon::Close))
                {
                    autosync::cancel();
                    state.repaint_requested = true;
                    ImGui::CloseCurrentPopup();
                    ImGui::CloseCurrentPopup();
                }
            }
            else
            {
                if (have_result && (applied || cached_hit))
                {
                    const char *badge =
                        applied ? (cached_hit ? "Cached" : "Auto-synced")
                                : "Cached";
                    menu_row(badge, UiIcon::Check, false, false, true, false);
                }
                const bool sync_enabled = compiled && has_local;
                const bool force = have_result || applied;
                const char *sync_label = force ? "Re-sync" : "Auto-sync";
                const bool sync_clicked =
                    menu_row(sync_label, UiIcon::Refresh, false, false, false,
                             sync_enabled);
                if (sync_clicked)
                {
                    if (autosync::start_for_track(state, track, force))
                    {
                        ImGui::CloseCurrentPopup();
                        ImGui::CloseCurrentPopup();
                    }
                    state.repaint_requested = true;
                }
                else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
                         !sync_enabled)
                {
                    const std::string tip =
                        !compiled ? autosync::disabled_reason()
                                  : "Download track to auto-sync";
                    ImGui::SetTooltip("%s", tip.c_str());
                }
                if (have_result && applied)
                {
                    if (menu_row("Revert", UiIcon::Close))
                    {
                        autosync::revert(state);
                        ImGui::CloseCurrentPopup();
                        ImGui::CloseCurrentPopup();
                    }
                }
                if (!err.empty())
                {
                    menu_row(err.c_str(), UiIcon::Info, false, false, false,
                             false);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", err.c_str());
                }
            }
            sub_dl->ChannelsSetCurrent(0);
            menu_paint_panel(sub_dl, ImGui::GetWindowPos(), submenu_end(),
                             panel_rounding, surface, border, g_menu_alpha);
            sub_dl->ChannelsMerge();
            s_sync_submenu_h = ImGui::GetWindowSize().y;
            ImGui::EndPopup();
        }
    }

    if (show_save_artist)
    {
        const bool saved = is_artist_saved(state, track.artist_id);
        if (menu_row(saved ? "Remove saved artist" : "Save artist",
                     UiIcon::Bookmark, false, false, saved))
        {
            if (saved)
                remove_saved_artist(state, track.artist_id);
            else
            {
                SavedArtist a;
                a.browse_id = track.artist_id;
                a.name = track.artist.empty() ? "Unknown Artist" : track.artist;
                a.thumbnail_url = track.thumbnail_url;
                save_artist(state, a);
            }
        }
    }
    if (show_save_album)
    {
        const bool saved = is_album_saved(state, track.album_id);
        if (menu_row(saved ? "Remove saved album" : "Save album",
                     UiIcon::Bookmark, false, false, saved))
        {
            if (saved)
                remove_saved_album(state, track.album_id);
            else
            {
                SavedAlbum a;
                a.browse_id = track.album_id;
                a.title = track.album.empty() ? "Unknown Album" : track.album;
                a.artist = track.artist;
                a.thumbnail_url = track.thumbnail_url;
                save_album(state, a);
            }
        }
    }

    const ImVec2 add_trigger = ImGui::GetCursorScreenPos();
    const bool open_add_playlist =
        menu_row("Add to playlist", UiIcon::Playlist, false, true) ||
        g_menu_add_to_playlist;
    g_menu_add_to_playlist = false;
    if (open_add_playlist)
        ImGui::OpenPopup("##add_to_playlist");
    static char new_name[128] = "";
    static bool s_add_menu_open = false;
    place_submenu(add_trigger, s_add_submenu_h);
    if (ImGui::BeginPopup("##add_to_playlist"))
    {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImDrawList *sub_dl = ImGui::GetWindowDrawList();
        sub_dl->ChannelsSplit(2);
        sub_dl->ChannelsSetCurrent(1);
        if (!s_add_menu_open)
        {
            new_name[0] = '\0';
            s_add_menu_open = true;
        }
        const bool has_local = !state.playlists.empty();
        const bool has_yt = !backend_is_guest() && !state.youtube_playlists.empty();
        if (has_local || has_yt)
        {
            const float list_h =
                std::min(240.0f * m.layout_scale,
                         ImGui::GetIO().DisplaySize.y * 0.30f);
            if (ImGui::BeginChild("##pl_list", ImVec2(0.0f, list_h),
                                  ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
            {
                for (int i = 0; i < (int)state.playlists.size(); ++i)
                {
                    const auto &pl = state.playlists[i];
                    if (menu_row(pl.name.c_str(), UiIcon::Playlist))
                    {
                        state.playlists[i].tracks.push_back(track);
                        save_playlist(pl.name, state.playlists[i].tracks);
                        wb_sync_playlist(pl.name, state.playlists[i].tracks);
                        ui_notify(UiNotifyType::Success, "Added to playlist",
                                  pl.name + " \xC2\xB7 " +
                                      (track.title.empty() ? "Track" : track.title),
                                  3.0f);
                        ImGui::CloseCurrentPopup();
                        ImGui::CloseCurrentPopup();
                    }
                }
                if (has_yt)
                {
                    if (has_local)
                        menu_divider();
                    ui_push_small();
                    ImGui::TextColored(ui_c().text_muted, "YouTube Music");
                    ImGui::PopFont();
                    for (int i = 0; i < (int)state.youtube_playlists.size(); ++i)
                    {
                        const YouTubePlaylist &pl = state.youtube_playlists[i];
                        ImGui::PushID(700000 + i);
                        if (menu_row(pl.title.empty() ? "Untitled" : pl.title.c_str(),
                                     UiIcon::Video))
                        {
                            if (pl.id == "LM")
                            {
                                if (writeback_enabled())
                                {
                                    wb_like(track.id, true);
                                    ui_notify(UiNotifyType::Success, "Liked",
                                              "Added to Liked Music.", 3.0f);
                                }
                                else
                                {
                                    ui_notify(UiNotifyType::Info, "Sync is off",
                                              "Enable Settings \xE2\x86\x92 YouTube "
                                              "Music \xE2\x86\x92 Sync to YouTube "
                                              "Music to use Liked Music.",
                                              6.0f);
                                }
                            }
                            else
                            {
                                const std::string pid = pl.id;
                                const std::string vid = track.id;
                                const std::string name = pl.title;
                                writeback_enqueue([pid, vid, name] {
                                    if (!backend_add_playlist_items(pid, {vid}))
                                    {
                                        BackendError err = take_backend_error();
                                        ui_notify(UiNotifyType::Error,
                                                  "Couldn't add to playlist",
                                                  err ? err.message
                                                      : "YouTube Music did not "
                                                        "accept the request.",
                                                  6.0f);
                                    }
                                    (void)name;
                                });
                                if (state.youtube_playlist_loaded_id == pl.id)
                                {
                                    auto cur = std::atomic_load(
                                        &state.youtube_playlist_tracks);
                                    if (cur)
                                    {
                                        auto copy = std::make_shared<std::vector<Track>>(*cur);
                                        copy->push_back(track);
                                        std::atomic_store(
                                            &state.youtube_playlist_tracks,
                                            std::shared_ptr<const std::vector<Track>>(copy));
                                    }
                                }
                                ui_notify(UiNotifyType::Success, "Added to playlist",
                                          (name.empty() ? "YouTube playlist" : name) +
                                              " updated.",
                                          3.5f);
                            }
                            ImGui::CloseCurrentPopup();
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::PopID();
                    }
                }
            }
            ImGui::EndChild();
            menu_divider();
        }
        {
            const float field_pad_y =
                std::max(4.0f, (m.control_h - ImGui::GetTextLineHeight()) * 0.5f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2(m.space_3, field_pad_y));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radius_sm);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_overlay_vec4(0.06f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_overlay_vec4(0.09f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_overlay_vec4(0.12f));
            ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            ImGui::InputTextWithHint("##new_playlist", "Playlist name", new_name,
                                     sizeof(new_name));
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }
        if (menu_row("New playlist", UiIcon::Plus))
        {
            std::string name = new_name;
            if (!name.empty())
            {
                Playlist pl;
                pl.name = name;
                pl.tracks.push_back(track);
                state.playlists.push_back(pl);
                save_playlist(name, pl.tracks);
                wb_sync_playlist(name, pl.tracks);
                new_name[0] = '\0';
            }
        }
        sub_dl->ChannelsSetCurrent(0);
        menu_paint_panel(sub_dl, ImGui::GetWindowPos(),
                         submenu_end(),
                         panel_rounding, surface, border, g_menu_alpha);
        sub_dl->ChannelsMerge();
        s_add_submenu_h = ImGui::GetWindowSize().y;
        ImGui::EndPopup();
    }
    else
    {
        s_add_menu_open = false;
    }

    if (!local && !track.id.empty() && !cached)
    {
        const char *label = podcast_style ? "Download episode" : "Download audio";
        if (menu_row(label, UiIcon::Download))
        {
            if (podcast_style)
            {
                if (download_requested)
                    *download_requested = true;
            }
            else
            {
                state.download_request_id = track.id;
                state.download_request_title = track.title;
                state.repaint_requested = true;
            }
        }
    }
    if (!local && !track.id.empty() && !podcast_style && !video_cached)
    {
        if (menu_row("Download video", UiIcon::Video))
        {
            state.video_download_request_id = track.id;
            state.video_download_request_title = track.title;
        }
    }

    menu_divider();

    // ---- Group 3: Browse / Info ----
    if (!local && (!track.artist_id.empty() || !track.id.empty()))
    {
        if (menu_row("View artist", UiIcon::Artist))
        {
            leave_immersive();
            open_artist_from_track(state, track);
            ImGui::CloseCurrentPopup();
        }
    }
    if (!local &&
        (!track.album_id.empty() || !track.album.empty() || !track.id.empty()))
    {
        if (menu_row("View album", UiIcon::Album))
        {
            leave_immersive();
            open_album_from_track(state, track);
            ImGui::CloseCurrentPopup();
        }
    }
    if (menu_row("Song info", UiIcon::Info))
    {
        ui_song_about_request(track);
        ImGui::CloseCurrentPopup();
    }

    // ---- Group 4: External ----
    if (has_youtube)
    {
        menu_divider();
        const ImVec2 yt_trigger = ImGui::GetCursorScreenPos();
        if (menu_row("YouTube", UiIcon::Video, false, true))
            ImGui::OpenPopup("##youtube_links");
        place_submenu(yt_trigger, s_yt_submenu_h);
        if (ImGui::BeginPopup("##youtube_links"))
        {
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
            ImDrawList *sub_dl = ImGui::GetWindowDrawList();
            sub_dl->ChannelsSplit(2);
            sub_dl->ChannelsSetCurrent(1);
            const std::string yt_url = "https://www.youtube.com/watch?v=" + track.id;
            if (menu_row("Open on YouTube", UiIcon::Expand))
            {
                ui_open_external_url(yt_url);
                ImGui::CloseCurrentPopup();
                ImGui::CloseCurrentPopup();
            }
            if (menu_row("Copy YouTube link", UiIcon::Copy))
            {
                ui_copy_to_clipboard(yt_url);
                ImGui::CloseCurrentPopup();
                ImGui::CloseCurrentPopup();
            }
            sub_dl->ChannelsSetCurrent(0);
            menu_paint_panel(sub_dl, ImGui::GetWindowPos(), submenu_end(),
                             panel_rounding, surface, border, g_menu_alpha);
            sub_dl->ChannelsMerge();
            s_yt_submenu_h = ImGui::GetWindowSize().y;
            ImGui::EndPopup();
        }
    }

    // ---- Group 4: Danger / hide section ----
    if (has_danger)
    {
        menu_divider();
        if (!local)
        {
            if (menu_row("Ban this song", UiIcon::Ban, true))
            {
                ban_track_action(state, track);
                ImGui::CloseCurrentPopup();
            }
            if (artists.size() > 1)
            {
                const ImVec2 ban_trigger = ImGui::GetCursorScreenPos();
                if (menu_row("Ban artist", UiIcon::Ban, true, true))
                    ImGui::OpenPopup("##ban_artist");
                place_submenu(ban_trigger, s_ban_submenu_h);
                if (ImGui::BeginPopup("##ban_artist"))
                {
                    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
                    ImDrawList *sub_dl = ImGui::GetWindowDrawList();
                    sub_dl->ChannelsSplit(2);
                    sub_dl->ChannelsSetCurrent(1);
                    for (std::size_t a = 0; a < artists.size(); ++a)
                    {
                        ImGui::PushID((int)a);
                        if (menu_row(artists[a].c_str(), UiIcon::Ban, true))
                        {
                            ban_artist_action(state,
                                              a == 0 ? track.artist_id : std::string(),
                                              artists[a]);
                            ImGui::CloseCurrentPopup();
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::PopID();
                    }
                    sub_dl->ChannelsSetCurrent(0);
                    menu_paint_panel(sub_dl, ImGui::GetWindowPos(), submenu_end(),
                                     panel_rounding, surface, border, g_menu_alpha);
                    sub_dl->ChannelsMerge();
                    s_ban_submenu_h = ImGui::GetWindowSize().y;
                    ImGui::EndPopup();
                }
            }
            else if (menu_row("Ban artist", UiIcon::Ban, true))
            {
                ban_artist_action(state, track.artist_id,
                                  artists.empty() ? track.artist : artists.front());
                ImGui::CloseCurrentPopup();
            }
        }
        if (remove_audio)
        {
            if (menu_row("Remove download", UiIcon::Trash, true))
            {
                if (podcast_style)
                {
                    if (download_remove)
                        *download_remove = true;
                }
                else
                {
                    delete_downloaded_track(state, track.id);
                    ui_notify(UiNotifyType::Success, "Download removed",
                              track.title.empty() ? "The cached audio was deleted."
                                                  : track.title + " was removed from disk.",
                              4.0f);
                }
                ImGui::CloseCurrentPopup();
            }
        }
        if (remove_video)
        {
            if (menu_row("Remove video download", UiIcon::Trash, true))
            {
                delete_cached_video(track.id);
                g_downloads_dirty = true;
                ui_notify(UiNotifyType::Success, "Video removed",
                          track.title.empty() ? "The cached video was deleted."
                                              : track.title,
                          4.0f);
                ImGui::CloseCurrentPopup();
            }
        }
        if (can_remove_from_playlist)
        {
            if (menu_row("Remove from playlist", UiIcon::Close))
            {
                auto &tracks = state.playlists[state.selected_playlist_index].tracks;
                tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                            [&](const Track &t) { return t.id == track.id; }),
                             tracks.end());
                save_playlist(state.playlists[state.selected_playlist_index].name, tracks);
                wb_sync_playlist(state.playlists[state.selected_playlist_index].name, tracks);
                ImGui::CloseCurrentPopup();
            }
        }
        if (allow_delete)
        {
            const char *delete_label =
                in_downloads ? "Delete offline copy" : "Delete download";
            if (menu_row(delete_label, UiIcon::Trash, true))
            {
                if (delete_requested)
                    *delete_requested = true;
                ImGui::CloseCurrentPopup();
            }
        }
    }

    menu_scrollbar(g_menu_alpha);
    menu_dl->ChannelsSetCurrent(0);
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    menu_paint_panel(menu_dl, wp, ImVec2(wp.x + ws.x, wp.y + ws.y),
                     panel_rounding, surface, border, g_menu_alpha);
    menu_dl->ChannelsMerge();

    // Remember the measured size and the exact clamped position for the next
    // frame; first frame's estimate can differ slightly by content height.
    s_size = ws;
    const ImVec2 wanted = clamp_menu_pos(s_anchor, ws);
    if (std::fabs(wanted.x - s_pos.x) > 0.5f ||
        std::fabs(wanted.y - s_pos.y) > 0.5f)
    {
        s_pos = wanted;
        state.repaint_requested = true;
        if (ui_animations_enabled())
            ui_anim_request();
    }

    ImGui::PopStyleVar(); // Alpha
    ImGui::EndPopup();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(6);
    g_menu_alpha = 1.0f;
}

// Row pitch (height + spacing) for a ui_track_row() with the given options,
// so callers can drive an ImGuiListClipper without duplicating the height
// math (it must match ui_track_row's internals).
float ui_track_row_pitch(float art_size, bool compact)
{
    const UiMetrics &m = ui_m();
    const float art = art_size > 0.0f ? art_size : ui_elem("list_thumb", compact ? 40.0f : 48.0f);
    const float title_base = (compact ? 21.0f : 24.0f) * ui_elem_mult("list_title");
    const float meta_base = (compact ? 16.5f : 18.0f) * ui_elem_mult("list_meta");
    const float title_line = title_base * m.text_scale * 1.22f;
    const float meta_line = meta_base * m.text_scale * 1.24f;
    const float row_scale = ui_elem("list_row", 1.0f);
    const float pad_y = (compact ? m.space_1 : m.row_pad_y) * row_scale;
    const float row_h = std::max(art, title_line + m.space_1 + meta_line) + pad_y * 2.0f;
    return row_h + ImGui::GetStyle().ItemSpacing.y;
}

int ui_reveal_base(float list_top_screen_y, float row_pitch)
{
    if (!(row_pitch > 1.0f))
        return 0;
    // The draw list's clip rect is the visible viewport of the scroll child.
    // Rows whose bottom sits above it are fully scrolled out.
    const float clip_top = ImGui::GetWindowDrawList()->GetClipRectMin().y;
    if (clip_top <= list_top_screen_y)
        return 0;
    return (int)std::floor((clip_top - list_top_screen_y) / row_pitch);
}


// ----------------------------------------------------------------------
// Hero pill button + cover tile, shared by the Radio and list-page heroes.
// ----------------------------------------------------------------------
static std::unordered_map<ImGuiID, float> g_pill_hover;
static std::unordered_map<ImGuiID, double> g_pill_pulse;

float ui_pill_hover_value(ImGuiID id, bool hovered)
{
    ui_prune_hover_map(g_pill_hover);
    float &h = g_pill_hover[id];
    const float target = hovered ? 1.0f : 0.0f;
    h = ui_animations_enabled() ? ui_anim_approach(h, target, 16.0f) : target;
    if (std::fabs(h - target) > 0.004f)
        ui_anim_request();
    return h;
}

float ui_pill_pulse_value(ImGuiID id, double now, bool clicked)
{
    if (clicked)
    {
        g_pill_pulse[id] = now;
        ui_anim_request();
    }
    auto it = g_pill_pulse.find(id);
    if (it == g_pill_pulse.end())
        return 1.0f;
    const float p = (float)((now - it->second) / 0.45);
    if (p >= 0.0f && p < 1.0f)
        ui_anim_request();
    return p;
}

void ui_draw_cover(ImDrawList *dl, const std::string &url, ImVec2 pmin, ImVec2 pmax,
                       float rounding, float alpha, UiIcon fallback, const char *scope,
                       bool instant, bool skip_texture_fade)
{
    if (instant)
        alpha = 1.0f; // hero art: never dimmed by the entrance/reveal fades
    if (alpha <= 0.001f)
        return;

    const ImU32 bg = ui_with_alpha(ImGui::GetColorU32(ui_c().surface_hover), alpha);
    const ImU32 bd = ui_with_alpha(ui_border_u32(), alpha);
    dl->AddRectFilled(pmin, pmax, bg, rounding);
    dl->AddRect(pmin, pmax, bd, rounding, 0, 1.0f);

    const ImVec2 centre((pmin.x + pmax.x) * 0.5f, (pmin.y + pmax.y) * 0.5f);
    // The fallback icon is only for "nothing to show" (no URL at all). When a
    // real cover URL exists, the tile stays a plain surface until the texture
    // is ready -- a placeholder flashing over a cached cover is worse than a
    // quiet empty tile.
    if (url.empty())
        ui_draw_icon(dl, fallback, centre, (pmax.x - pmin.x) * 0.30f,
                     ui_with_alpha(ui_text_muted_u32(), alpha), 1.4f);

    // Never downgrade: if `url` has no ready texture, fall back to the last
    // texture that rendered for this scope (a hero's cover URL can briefly
    // point at an unloaded image while a background list re-scan or station
    // refresh runs). And when the URL does switch to a loaded texture, the
    // old image cross-fades out underneath -- the first-sighting reveal fade
    // of the new URL must never expose the placeholder.
    static std::unordered_map<std::string, std::string> s_scope_cover;
    const std::string scope_key = scope ? scope : "";
    std::string use = url;
    TextureInfo ti = url.empty() ? TextureInfo{} : texture_info(url);
    std::string prev_url;
    TextureInfo prev_ti{};
    auto it = s_scope_cover.find(scope_key);
    if (it != s_scope_cover.end() && it->second != url)
    {
        prev_url = it->second;
        prev_ti = texture_info(prev_url);
        if (!ti.id && prev_ti.id)
        {
            use = prev_url; // new one not ready: keep the old art on screen
            ti = prev_ti;
            prev_ti = TextureInfo{};
        }
    }
    if (ti.id)
        s_scope_cover[scope_key] = use;
    if (!ti.id)
        return;

    // Hero tiles (instant) skip the first-sighting reveal fade entirely: a
    // cached cover must be fully opaque on its very first frame.
    const float fade = (instant || skip_texture_fade)
                           ? 1.0f
                           : ui_anim_texture_alpha(use);

    // Outgoing cover fades out under the incoming one.
    if (prev_ti.id && fade < 1.0f)
    {
        float pu0, pv0, pu1, pv1;
        if (cover_uv(prev_ti, pmax.x - pmin.x, pmax.y - pmin.y, pu0, pv0, pu1, pv1))
        {
            const ImU32 ptint =
                IM_COL32(255, 255, 255, (int)(255.0f * alpha * (1.0f - fade)));
            if (ptint != 0)
                dl->AddImageRounded((ImTextureID)(intptr_t)prev_ti.id, pmin, pmax,
                                    ImVec2(pu0, pv0), ImVec2(pu1, pv1), ptint, rounding);
        }
    }

    float u0, v0, u1, v1;
    if (!cover_uv(ti, pmax.x - pmin.x, pmax.y - pmin.y, u0, v0, u1, v1))
        return;
    const ImU32 tint = IM_COL32(255, 255, 255, (int)(255.0f * alpha * fade));
    if (tint == 0)
        return;
    dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, pmin, pmax, ImVec2(u0, v0), ImVec2(u1, v1),
                        tint, rounding);
}

// A small outlined pill used for the hero metadata ("ENDLESS", track count,
// duration). Returns its width so the caller can pack chips left to right.
float ui_meta_chip(ImDrawList *dl, const UiMetrics &m, const char *text, ImVec2 pos,
                             bool accent, float alpha)
{
    ImFont *font = g_ui_fonts.medium;
    const float fs = 13.5f * m.text_scale;
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
    const float pad_x = 11.0f * m.layout_scale;
    const float w = ts.x + pad_x * 2.0f;
    const float h = 24.0f * m.layout_scale;
    const float rounding = h * 0.5f;

    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                      accent ? ui_accent_u32(0.16f * alpha)
                             : ui_overlay_u32(0.055f * alpha),
                      rounding);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h),
                accent ? ui_accent_u32(0.38f * alpha)
                       : ui_with_alpha(ui_border_u32(), 0.78f * alpha),
                rounding, 0, 1.0f);
    dl->AddText(font, fs,
                ImVec2(pos.x + pad_x, pos.y + (h - ts.y) * 0.5f),
                ui_with_alpha(accent ? ui_accent_text_u32() : ui_text_u32(),
                              (accent ? 0.96f : 0.82f) * alpha),
                text);
    return w;
}

bool ui_pill_button(const char *id, const char *label, UiIcon icon, ImVec2 pos, ImVec2 size,
                       bool primary, float alpha, bool enabled)
{
    const UiMetrics &pill_m = ui_m();
    const float pill_text_w =
        (label && label[0])
            ? g_ui_fonts.medium
                  ->CalcTextSizeA(16.0f * pill_m.text_scale, FLT_MAX, 0.0f, label)
                  .x
            : 0.0f;
    if (size.y <= 0.0f)
        size.y = pill_m.control_h;
    if (size.x <= 0.0f)
    {
        // Auto width: icon + label with a comfortable capsule padding.
        size.x = 15.0f * pill_m.layout_scale +
                 (pill_text_w > 0.0f ? 8.0f * pill_m.layout_scale + pill_text_w : 0.0f) +
                 size.y * 0.9f;
    }
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushID(id);
    const ImGuiID uid = ImGui::GetID("##radio_pill");
    if (!enabled)
        ImGui::BeginDisabled();
    ImGui::InvisibleButton("##radio_pill", size);
    const ui_kbd::ItemResult kb = enabled ? ui_kbd::item(size.y * 0.5f)
                                          : ui_kbd::ItemResult{};
    const bool hovered = enabled && (ImGui::IsItemHovered() || kb.focused);
    bool clicked = enabled && (ImGui::IsItemClicked() || kb.activated);
    if (!enabled)
        ImGui::EndDisabled();
    ImGui::PopID();

    const float press_a = enabled ? alpha : alpha * 0.42f;
    const float hv = ui_pill_hover_value(uid, hovered);
    const float pulse = ui_pill_pulse_value(uid, ImGui::GetTime(), clicked);

    const float press = (pulse >= 0.0f && pulse < 0.4f)
                            ? std::sin(std::clamp(pulse / 0.4f, 0.0f, 1.0f) * 3.14159265f) * 0.02f
                            : 0.0f;
    const float scale = enabled ? (1.0f + 0.015f * hv - press) : 1.0f;

    const ImVec2 centre(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);
    auto P = [&](ImVec2 p) {
        return ImVec2(centre.x + (p.x - centre.x) * scale, centre.y + (p.y - centre.y) * scale);
    };

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float rounding = size.y * 0.5f;

    if (pulse >= 0.0f && pulse < 1.0f)
    {
        const float pr = ui_anim_ease_out(pulse);
        const float grow = size.y * 0.22f * pr;
        dl->AddRect(P(ImVec2(pos.x - grow, pos.y - grow)),
                    P(ImVec2(pos.x + size.x + grow, pos.y + size.y + grow)),
                    ui_accent_u32(0.45f * (1.0f - pr) * press_a), rounding + grow, 0, 1.5f);
    }

    if (primary)
    {
        if (hv > 0.01f)
            dl->AddRectFilled(P(ImVec2(pos.x - 3.0f, pos.y - 3.0f)),
                              P(ImVec2(pos.x + size.x + 3.0f, pos.y + size.y + 3.0f)),
                              ui_accent_u32(0.16f * hv * press_a), rounding + 3.0f);
        dl->AddRectFilled(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                          ui_accent_u32((0.88f + 0.12f * hv) * press_a), rounding);
    }
    else
    {
        dl->AddRectFilled(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                          ImGui::GetColorU32(ImVec4(1, 1, 1, (0.035f + 0.045f * hv) * press_a)),
                          rounding);
        dl->AddRect(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                    ui_with_alpha(ui_border_u32(), (0.7f + 0.3f * hv) * press_a),
                    rounding, 0, 1.0f);
    }

    ImFont *font = g_ui_fonts.medium;
    const float fs = 16.0f * ui_m().text_scale;
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
    const float icon_size = 15.0f * ui_m().layout_scale;
    const float gap = 8.0f * ui_m().layout_scale;
    const float group_w = icon_size + (ts.x > 0.0f ? gap + ts.x : 0.0f);
    const float gx = pos.x + (size.x - group_w) * 0.5f;
    const float gy = pos.y + (size.y - ts.y) * 0.5f;

    const ImU32 text_col = primary ? ui_with_alpha(ui_col(ui_c().on_accent), press_a)
                                   : ui_with_alpha(hv > 0.5f ? ui_text_u32() : ui_text_dim_u32(), press_a);
    const ImU32 icon_col = primary ? text_col
                                   : ui_with_alpha(hv > 0.5f ? ui_accent_text_u32() : ui_text_muted_u32(), press_a);
    ui_draw_icon(dl, icon, ImVec2(gx + icon_size * 0.5f, centre.y), icon_size, icon_col, 1.7f);
    if (ts.x > 0.0f)
        dl->AddText(font, fs, ImVec2(gx + icon_size + gap, gy), text_col, label);

    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return clicked;
}

bool ui_touch_tap_recent()
{
    return ImGui::GetTime() - g_touch_click_time < 1.0;
}

// Same geometry and rhythm as the queue row actions (compact 30 px buttons,
// 2 px gap, 30 px hit height, rounded per-button hover tint).
static constexpr float kRowQuickBtnW = 30.0f;
static constexpr float kRowQuickBtnH = 30.0f;
static constexpr float kRowQuickGap = 2.0f;
static constexpr float kRowQuickTrayW = kRowQuickBtnW * 3.0f + kRowQuickGap * 2.0f;
static constexpr float kRowQuickTrayH = kRowQuickBtnH;

struct TrackRowGeom
{
    float title_base = 24.0f;
    float meta_base = 18.0f;
    float title_line = 0.0f;
    float meta_line = 0.0f;
    float pad_y = 0.0f;
    float row_pad_x = 0.0f;
    float rank_w = 0.0f;
    float art = 0.0f;
    float text_gap = 0.0f;
    float more_w = 0.0f;
    float del_w = 0.0f;
    float dur_w = 0.0f;
    float right_text_w = 0.0f;
    float mid_w = 0.0f;
    float hit_w = 0.0f;
    float text_x = 0.0f;
    float text_w = 0.0f;
    float row_h = 0.0f;
    float edge_right = 0.0f;
    float mid_left = 0.0f;
    float mid_right = 0.0f;
    bool tight = false;
    bool show_duration = false;
    bool show_delete_inline = false;
    bool show_right_text = false;
    bool show_album_col = false;
    bool show_plays_col = false;
};

static TrackRowGeom compute_track_row_geom(float full_w, const TrackRowOptions &opt,
                                            const UiMetrics &m)
{
    TrackRowGeom g;
    const float base_art = opt.art_size > 0.0f
                               ? opt.art_size
                               : ui_elem("list_thumb", opt.compact ? 40.0f : 48.0f);
    g.title_base = (opt.compact ? 21.0f : 24.0f) * ui_elem_mult("list_title");
    g.meta_base = (opt.compact ? 16.5f : 18.0f) * ui_elem_mult("list_meta");
    g.title_line = g.title_base * m.text_scale * 1.22f;
    g.meta_line = g.meta_base * m.text_scale * 1.24f;
    const float row_scale = ui_elem("list_row", 1.0f);
    g.pad_y = (opt.compact ? m.space_1 : m.row_pad_y) * row_scale;

    g.rank_w = opt.show_rank ? 34.0f * m.layout_scale : 0.0f;
    g.more_w = opt.show_context_menu ? 32.0f * m.layout_scale : 0.0f;
    const float del_w_full = opt.show_delete ? 104.0f * m.layout_scale : 0.0f;
    const float dur_w_full = opt.show_duration ? 58.0f * m.layout_scale : 0.0f;
    const float right_text_w_full =
        opt.right_text.empty()
            ? 0.0f
            : ui_measure_width(g_ui_fonts.body, g.meta_base, opt.right_text) + m.space_2;
    const float album_w_full =
        std::min(220.0f * m.layout_scale,
                 std::max(96.0f * m.layout_scale, full_w * 0.16f));
    const float plays_w_full = 66.0f * m.layout_scale;
    const float mid_w_full = opt.show_album ? album_w_full
                                            : (opt.show_plays ? plays_w_full : 0.0f);

    // At narrow list widths the fixed paddings, artwork, duration, optional
    // middle column and action buttons leave almost no room for the title.
    // Switch to a tighter row and fold away the secondary columns.
    const float normal_actions_w = g.more_w + del_w_full + m.space_2;
    const float normal_hit_w = std::max(1.0f, full_w - normal_actions_w);
    const float normal_text_x = m.row_pad_x + g.rank_w + base_art + m.space_3;
    const float normal_mid_extra = mid_w_full > 0.0f ? mid_w_full + m.space_3 : 0.0f;
    const float normal_text_w = std::max(
        1.0f, normal_hit_w - normal_text_x -
                  std::max(dur_w_full, right_text_w_full) - normal_mid_extra - m.space_2);
    g.tight = normal_text_w < 120.0f * m.layout_scale;

    g.row_pad_x = g.tight ? 8.0f * m.layout_scale : m.row_pad_x;
    g.text_gap = g.tight ? m.space_2 : m.space_3;
    g.art = g.tight ? std::min(base_art, 40.0f * m.layout_scale) : base_art;
    g.show_duration = opt.show_duration && !g.tight;
    g.show_delete_inline = opt.show_delete && !g.tight;
    g.show_right_text = !g.tight && !opt.right_text.empty();
    g.del_w = g.show_delete_inline ? del_w_full : 0.0f;
    g.dur_w = g.show_duration ? dur_w_full : 0.0f;
    g.right_text_w = g.show_right_text ? right_text_w_full : 0.0f;
    g.mid_w = g.tight ? 0.0f : mid_w_full;
    g.show_album_col = g.mid_w > 0.0f && opt.show_album;
    g.show_plays_col = g.mid_w > 0.0f && opt.show_plays && !opt.show_album;

    const float edge_w = std::max(g.dur_w, g.right_text_w);
    const float actions_w = g.more_w + g.del_w + m.space_2;
    g.hit_w = std::max(1.0f, full_w - actions_w);
    // Keep row text clear of the hover action cluster (like / playlist /
    // queue) as well as the album/plays + duration columns it overlays.
    const float quick_actions_w =
        (opt.show_context_menu && !g.tight) ? kRowQuickTrayW * m.layout_scale : 0.0f;
    const float columns_w =
        edge_w + (g.mid_w > 0.0f ? g.mid_w + m.space_3 : 0.0f);
    const float right_reserve = std::max(columns_w, quick_actions_w);
    g.edge_right = g.hit_w - m.space_2;
    g.mid_right = g.mid_w > 0.0f ? g.edge_right - edge_w - m.space_3 : 0.0f;
    g.mid_left = g.mid_w > 0.0f ? g.mid_right - g.mid_w : 0.0f;
    g.text_x = g.row_pad_x + g.rank_w + g.art + g.text_gap;
    g.text_w = std::max(1.0f, g.hit_w - g.text_x - right_reserve - m.space_2);
    g.row_h = std::max(g.art, g.title_line + m.space_1 + g.meta_line) + g.pad_y * 2.0f;
    return g;
}

TrackRowResult ui_track_row(AppState &state, const Track &track, int index, const TrackRowOptions &opt)
{
    TrackRowResult result;
    // The row is the navigation target; its inline buttons must not become
    // separate focus stops.
    ui_kbd::SuspendItems suspend_items;
    const UiMetrics &m = ui_m();
    ImGui::PushID(index);
    const float row_x = ImGui::GetCursorScreenPos().x;
    const float row_y = ImGui::GetCursorScreenPos().y;
    const float available_w = ImGui::GetContentRegionAvail().x;
    const float full_w = std::max(1.0f, available_w - std::max(0.0f, opt.right_pad));
    if (available_w <= 1.0f || full_w <= 1.0f)
    {
        ImGui::PopID();
        return result;
    }

    const TrackRowGeom geo = compute_track_row_geom(full_w, opt, m);
    const float title_base = geo.title_base;
    const float meta_base = geo.meta_base;
    const float title_line = geo.title_line;
    const float meta_line = geo.meta_line;
    const float rank_w = geo.rank_w;
    const float more_w = geo.more_w;
    const float del_w = geo.del_w;
    const float right_text_w = geo.right_text_w;
    const float mid_w = geo.mid_w;
    const float row_pad_x = geo.row_pad_x;
    const float art = geo.art;
    const float hit_w = geo.hit_w;
    const float text_x = row_x + geo.text_x;
    const float text_w = geo.text_w;
    const float row_h = geo.row_h;
    const bool show_duration = geo.show_duration;
    const bool show_delete_inline = geo.show_delete_inline;
    const bool show_right_text = geo.show_right_text;
    const bool show_album_col = geo.show_album_col;
    const bool show_plays_col = geo.show_plays_col;
    const float mid_left = row_x + geo.mid_left;
    const float mid_right = row_x + geo.mid_right;

    // Hover action capsule (like / add to playlist / add to queue), styled
    // like the Stats period segmented pills. It overlays the secondary columns
    // as they fade out.
    const float quick_btn_w = kRowQuickBtnW * m.layout_scale;
    const float quick_btn_h = kRowQuickBtnH * m.layout_scale;
    const float quick_gap = kRowQuickGap * m.layout_scale;
    const float quick_tray_w = kRowQuickTrayW * m.layout_scale;
    const float quick_tray_h = kRowQuickTrayH * m.layout_scale;
    const bool show_quick_actions =
        opt.show_context_menu && !geo.tight &&
        (hit_w - m.space_2 > geo.text_x + quick_tray_w + 24.0f * m.layout_scale);

    double reveal_start = opt.reveal_start;
    bool stagger_reveal = true;
    int stagger_index = opt.reveal_index;
    if (ui_animations_enabled() && !ui_scroll_top_animating() &&
        ImGui::IsRectVisible(ImVec2(row_x, row_y), ImVec2(row_x + full_w, row_y + row_h)))
    {
        int scroll_order = 0;
        const double scroll_start =
            ui_anim_scroll_reveal((int)state.current_tab, index, track.id, &scroll_order);
        if (scroll_start > reveal_start + 0.0005)
        {
            reveal_start = scroll_start;
            stagger_reveal = opt.stagger_scroll_reveal;
            stagger_index = scroll_order;
        }
    }

    float appear = 1.0f;
    float value_t = 1.0f;
    if (ui_animations_enabled() && reveal_start > 0.0)
    {
        const float dur = std::max(0.001f, ui_anim_duration(0.22f));
        const float delay = stagger_reveal
                                ? ui_anim_delay(0.018f * (float)std::min(stagger_index, 16))
                                : 0.0f;
        const double now = ImGui::GetTime();
        float t = (float)((now - reveal_start - delay) / dur);
        t = clampf(t, 0.0f, 1.0f);
        appear = ui_anim_ease_out(t);
        const float value_dur = std::max(0.001f, ui_anim_duration(0.55f));
        const float vt = clampf((float)((now - reveal_start - delay) / value_dur), 0.0f, 1.0f);
        value_t = ui_anim_ease_out(vt);
        if (t < 1.0f || vt < 1.0f)
            ui_anim_request();
    }
    const float slide = (1.0f - appear) * ui_anim_offset(ui_px(7.0f));
    // Scroll edges are handled by ui_draw_scroll_edge_fades(), which paints a
    // backdrop-matched gradient over the viewport; the row itself stays at
    // full opacity so nothing shows through it.
    const float draw_y = row_y + slide;
    ImDrawList *dl = ImGui::GetWindowDrawList();

    std::string title = track.title.empty() ? "Unknown Title" : track.title;
    std::string secondary = opt.secondary;
    if (secondary.empty())
        secondary = track.artist.empty() ? "Unknown Artist" : track.artist;
    if (track.is_video)
        secondary = "Video  \xC2\xB7  " + secondary;
    if (opt.show_plays && !show_plays_col)
    {
        int plays = play_count_for(state, track.id);
        if (plays > 0)
            secondary += "  \xC2\xB7  " + std::to_string(plays) + (plays == 1 ? " play" : " plays");
    }
    const float title_y = draw_y + (row_h - (title_line + m.space_1 + meta_line)) * 0.5f;
    const float title_fs = title_base * m.text_scale;
    const float meta_fs = meta_base * m.text_scale;
    const std::string title_draw = ui_ellipsize(g_ui_fonts.medium, title_base, title, text_w);
    const std::string meta_draw = ui_ellipsize(g_ui_fonts.body, meta_base, secondary, text_w);
    const ImVec2 meta_size =
        g_ui_fonts.body->CalcTextSizeA(meta_fs, FLT_MAX, 0.0f, meta_draw.c_str());
    const ImVec2 artist_min(text_x, title_y + title_line + m.space_1);
    const ImVec2 artist_max(artist_min.x + meta_size.x, artist_min.y + meta_size.y);
    bool artist_hovered = false;
    if (opt.artist_link && !meta_draw.empty())
    {
        const ImVec2 clip_min = dl->GetClipRectMin();
        const ImVec2 clip_max = dl->GetClipRectMax();
        const bool visible = artist_max.y >= clip_min.y && artist_min.y <= clip_max.y &&
                             artist_max.x >= clip_min.x && artist_min.x <= clip_max.x;
        artist_hovered = visible && ImGui::IsWindowHovered() &&
                         ImGui::IsMouseHoveringRect(artist_min, artist_max);
    }

    ImGui::SetCursorScreenPos(ImVec2(row_x, row_y));
    if (show_quick_actions)
        ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##track_row", ImVec2(hit_w, row_h),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const ImGuiID row_item_id = ImGui::GetItemID();
    const bool row_hovered = ImGui::IsItemHovered() && !artist_hovered;
    const bool row_double_raw = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    const bool row_right_raw = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    const bool row_left_raw = ImGui::IsItemClicked(ImGuiMouseButton_Left) && !artist_hovered;

    // Hover actions are submitted right after the row button so their clicks
    // take priority over the row's play gesture. They are drawn later, on top
    // of the region whose secondary columns fade out.
    bool quick_hovered = false;
    bool quick_click_captured = false;
    bool quick_hov[3] = {false, false, false};
    bool quick_liked = false;
    const float quick_x0 = row_x + hit_w - m.space_2 - quick_tray_w;
    const float quick_y0 = draw_y + (row_h - quick_tray_h) * 0.5f;
    if (show_quick_actions)
    {
        quick_liked = is_track_liked(state, track.id);
        const float quick_btn_y = quick_y0;
        for (int q = 0; q < 3; ++q)
        {
            ImGui::PushID(q);
            ImGui::SetCursorScreenPos(
                ImVec2(quick_x0 + (float)q * (quick_btn_w + quick_gap), quick_btn_y));
            ImGui::InvisibleButton("##quick_action", ImVec2(quick_btn_w, quick_btn_h));
            const bool qh = ImGui::IsItemHovered();
            const bool qc = ImGui::IsItemClicked();
            ImGui::PopID();
            quick_hov[q] = qh;
            if (qh)
            {
                quick_hovered = true;
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (q == 0)
                    ImGui::SetTooltip(quick_liked ? "Unlike" : "Like");
                else if (q == 1)
                    ImGui::SetTooltip("Play next");
                else
                    ImGui::SetTooltip("Add to queue");
            }
            if (qc)
            {
                quick_click_captured = true;
                if (q == 0)
                {
                    toggle_like(state, track);
                    quick_liked = !quick_liked;
                }
                else if (q == 1)
                {
                    if (queue_add_next(state, track))
                        ui_notify(UiNotifyType::Success, "Play next",
                                  track.title.empty() ? "Added to the queue."
                                                      : track.title + " will play next.",
                                  3.0f);
                    else
                        ui_notify(UiNotifyType::Info, "Already in queue",
                                  track.title.empty() ? "This song is already in the queue."
                                                      : track.title + " is already in the queue.",
                                  3.0f);
                }
                else
                {
                    if (queue_add_end(state, track))
                        ui_notify(UiNotifyType::Success, "Added to queue",
                                  track.title.empty() ? "Added to the queue."
                                                      : track.title + " added to the queue.",
                                  3.0f);
                    else
                        ui_notify(UiNotifyType::Info, "Already in queue",
                                  track.title.empty() ? "This song is already in the queue."
                                                      : track.title + " is already in the queue.",
                                  3.0f);
                }
            }
        }
        // Treat the whole capsule (including the small tray padding and the
        // seams between segments) as one hover target so moving between the
        // buttons never drops and replays the row hover animation.
        const ImVec2 mpos = ImGui::GetIO().MousePos;
        const bool in_tray =
            ImGui::IsWindowHovered() &&
            mpos.x >= quick_x0 && mpos.x <= quick_x0 + quick_tray_w &&
            mpos.y >= quick_y0 && mpos.y <= quick_y0 + quick_tray_h;
        if (in_tray)
        {
            quick_hovered = true;
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                quick_click_captured = true;
        }
    }

    // Fixed '...' slot, submitted before drawing so its hover state can be
    // painted together with the row without moving any columns.
    bool more_hovered = false;
    bool more_clicked = false;
    if (opt.show_context_menu)
    {
        const float action_x = row_x + hit_w + m.space_1;
        ImGui::SetCursorScreenPos(ImVec2(action_x, draw_y + (row_h - more_w) * 0.5f));
        ImGui::InvisibleButton("##track_more", ImVec2(more_w, more_w));
        more_hovered = ImGui::IsItemHovered();
        more_clicked = ImGui::IsItemClicked();
        if (more_hovered)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::SetTooltip("More");
        }
    }

    const bool hovered = row_hovered || quick_hovered;
    const bool keyboard_focused = ui_kbd::row_focused(index);
    const bool visual_range = ui_kbd::row_in_visual_range(index);
    if (visual_range && !state.selection_context.empty() && !track.id.empty())
        state.selected_track_ids.insert(track.id);
    const bool double_clicked = hovered && !quick_click_captured && row_double_raw;
    const bool right_clicked = hovered && !quick_hovered && row_right_raw;
    result.hovered = hovered;
    result.keyboard_focused = keyboard_focused;
    // Pipe the hovered/focused row to the main loop: after a short dwell it
    // warms the stream URL so a click starts instantly (see
    // prefetch_hovered_track).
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
    result.double_clicked = double_clicked;
    result.clicked = hovered && !quick_click_captured && row_left_raw;
    result.ctrl_clicked = result.clicked && ImGui::GetIO().KeyCtrl;
    result.shift_clicked = result.clicked && ImGui::GetIO().KeyShift;
    if (result.clicked)
        ui_kbd::row_clicked(index);
    if (opt.draggable && opt.drag_type)
    {
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
        {
            ImGui::SetDragDropPayload(opt.drag_type, &index, sizeof(int));
            ImGui::TextUnformatted(track.title.empty() ? "Unknown Title" : track.title.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload *payload = ImGui::AcceptDragDropPayload(opt.drag_type))
            {
                result.drop_received = true;
                result.drag_from = *(const int *)payload->Data;
                result.drop_to = index;
            }
            ImGui::EndDragDropTarget();
        }
    }

    ui_prune_hover_map(g_row_hover);
    float &hover_t = g_row_hover[row_item_id];
    const bool lit = hovered || keyboard_focused;
    if (ui_animations_enabled())
    {
        const float target = lit ? 1.0f : 0.0f;
        hover_t = ui_anim_approach(hover_t, target, 14.0f);
        if (std::fabs(hover_t - target) > 0.002f)
            ui_anim_request();
    }
    else
    {
        hover_t = lit ? 1.0f : 0.0f;
    }
    const float vis_hover = hover_t * appear;

    if ((right_clicked || ui_kbd::row_menu_requested(index)) && opt.show_context_menu)
        ImGui::OpenPopup("TrackContextMenu");

    const bool current = (!state.current_track_id.empty() && track.id == state.current_track_id);
    const ImVec2 row_min(row_x, draw_y);
    const ImVec2 row_max(row_x + full_w, draw_y + row_h);
    ui_kbd::hint_row(index, row_min, row_max);
    // Flat rows: transparent at rest, with a borderless tonal wash only on
    // hover or active/selected rows. No per-row box or outline.
    if (current)
        dl->AddRectFilled(row_min, row_max,
                          ui_accent_u32((0.080f + 0.025f * vis_hover) * appear), m.radius_md);
    else if (opt.selected || visual_range)
        dl->AddRectFilled(row_min, row_max, ui_accent_u32(0.060f * appear), m.radius_md);
    else if (vis_hover > 0.001f)
        dl->AddRectFilled(row_min, row_max,
                          ui_overlay_u32(0.038f * vis_hover * appear), m.radius_md);
    if (keyboard_focused)
        dl->AddRectFilled(row_min, row_max, ui_accent_u32(0.070f * appear), m.radius_md);
    if (keyboard_focused)
        ui_kbd::draw_ring(row_min, row_max, m.radius_md);

    if (opt.show_rank)
    {
        char rank[16];
        std::snprintf(rank, sizeof(rank), "%d", opt.rank);
        ImFont *rf = g_ui_fonts.medium;
        float fs = 18.0f * m.text_scale;
        ImVec2 rs = rf->CalcTextSizeA(fs, FLT_MAX, 0, rank);
        dl->AddText(rf, fs, ImVec2(row_x + row_pad_x + (rank_w - rs.x) * 0.5f, draw_y + (row_h - rs.y) * 0.5f),
                    ui_with_alpha(current ? ui_accent_text_u32() : ui_text_muted_u32(), appear), rank);
    }

    const float art_x = row_x + row_pad_x + rank_w;
    const float art_y = draw_y + (row_h - art) * 0.5f;
    ImVec2 amin(art_x, art_y);
    ImVec2 amax(art_x + art, art_y + art);
    const float art_r = std::max(m.radius_sm, 7.5f * m.layout_scale);
    draw_art(dl, track.thumbnail_url, amin, amax, art_r, false, appear);
    if (current && state.playing && vis_hover < 0.35f)
    {
        // Live animated 3-bar mini equalizer on the currently playing track
        const float eq_a = (1.0f - vis_hover / 0.35f) * appear;
        dl->AddRectFilled(amin, amax, IM_COL32(0, 0, 0, (int)(128.0f * eq_a)), art_r);
        const ImVec2 c((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);
        const float bw = std::max(2.5f, art * 0.075f);
        const float bgap = bw * 1.15f;
        const float max_bh = art * 0.42f;
        const float t_eq = ui_animations_enabled() ? (float)ImGui::GetTime() : 0.0f;
        const float speeds[3] = {5.4f, 7.1f, 6.2f};
        const float phases[3] = {0.0f, 1.9f, 3.7f};
        for (int b = 0; b < 3; ++b)
        {
            const float h01 = 0.28f + 0.72f * (0.5f + 0.5f * std::sin(t_eq * speeds[b] + phases[b]));
            const float bh = max_bh * h01;
            const float bx = c.x + ((float)b - 1.0f) * (bw + bgap);
            dl->AddRectFilled(ImVec2(bx - bw * 0.5f, c.y + max_bh * 0.45f - bh),
                              ImVec2(bx + bw * 0.5f, c.y + max_bh * 0.45f),
                              ui_with_alpha(ui_accent_text_u32(), eq_a), bw * 0.5f);
        }
        if (ui_animations_enabled())
            ui_anim_request();
    }
    if (vis_hover > 0.001f && opt.show_art_play)
    {
        dl->AddRectFilled(amin, amax, IM_COL32(0, 0, 0, (int)(112.0f * vis_hover)), art_r);
        const ImVec2 pc((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);
        const float badge_r = art * 0.28f;
        dl->AddCircleFilled(pc, badge_r, ui_with_alpha(ui_accent_u32(1.0f), 0.92f * vis_hover), 24);
        ui_draw_icon(dl, UiIcon::Play, ImVec2(pc.x + 1.0f * m.layout_scale, pc.y),
                     art * 0.26f, ui_with_alpha(ui_col(ui_c().on_accent), vis_hover), 1.5f);
    }

    const ImVec2 clip_min(text_x - 2.0f, draw_y);
    const ImVec2 clip_max(text_x + text_w + 2.0f, draw_y + row_h);
    dl->PushClipRect(clip_min, clip_max, true);
    dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(text_x, title_y),
                ui_with_alpha(current ? ui_accent_text_u32() : ui_text_u32(), appear),
                title_draw.c_str());
    if (artist_hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddText(g_ui_fonts.body, meta_fs, artist_min,
                ui_with_alpha(artist_hovered && opt.artist_link ? ui_text_u32()
                                                               : ui_text_dim_u32(),
                              (artist_hovered && opt.artist_link ? 0.94f : 1.0f) * appear),
                meta_draw.c_str());
    if (artist_hovered && opt.artist_link)
    {
        const float uy = artist_min.y + meta_size.y - ui_px(0.5f);
        dl->AddLine(ImVec2(artist_min.x, uy),
                    ImVec2(artist_min.x + meta_size.x, uy),
                    ui_with_alpha(ui_accent_text_u32(), 0.78f * appear),
                    std::max(1.0f, ui_px(1.1f)));
    }
    dl->PopClipRect();

    const float num_alpha =
        appear * (1.0f - clampf(vis_hover, 0.0f, 1.0f));
    if (show_album_col)
    {
        const std::string album_draw =
            ui_ellipsize(g_ui_fonts.body, meta_base, track.album.empty() ? "—" : track.album, mid_w);
        if (!album_draw.empty())
        {
            const float fs = meta_base * m.text_scale;
            const ImVec2 asize = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0, album_draw.c_str());
            dl->AddText(g_ui_fonts.body, fs,
                        ImVec2(mid_left, draw_y + (row_h - asize.y) * 0.5f),
                        ui_with_alpha(ui_text_muted_u32(), num_alpha), album_draw.c_str());
        }
    }
    else if (show_plays_col)
    {
        const int plays = play_count_for(state, track.id);
        const int shown = (int)std::lround((double)plays * clampf(value_t, 0.0f, 1.0f));
        const std::string ptxt = std::to_string(shown);
        const float fs = meta_base * m.text_scale;
        const ImVec2 psize = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0, ptxt.c_str());
        const float icon_s = 9.0f * m.layout_scale;
        const float icon_gap = m.space_1;
        const float group_w = icon_s + icon_gap + psize.x;
        const float gx = mid_right - group_w;
        const float cy = draw_y + row_h * 0.5f;
        // Tiny play glyph makes the number read as a play count without a
        // column label above the list.
        ui_draw_icon(dl, UiIcon::Play, ImVec2(gx + icon_s * 0.5f, cy), icon_s,
                     ui_with_alpha(ui_accent_text_u32(), 0.62f * num_alpha), 1.3f);
        dl->AddText(g_ui_fonts.body, fs,
                    ImVec2(gx + icon_s + icon_gap, cy - psize.y * 0.5f),
                    ui_with_alpha(ui_text_dim_u32(), num_alpha), ptxt.c_str());
    }

    if (show_duration && track.duration_sec > 0)
    {
        const int shown_sec = (int)std::lround((double)track.duration_sec *
                                               clampf(value_t, 0.0f, 1.0f));
        const std::string dur = fmt_seconds(shown_sec);
        float fs = meta_base * m.text_scale;
        ImVec2 ds = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0, dur.c_str());
        float dx = row_x + hit_w - ds.x - m.space_2;
        dl->AddText(g_ui_fonts.body, fs, ImVec2(dx, draw_y + (row_h - ds.y) * 0.5f),
                    ui_with_alpha(ui_text_dim_u32(), num_alpha), dur.c_str());
    }
    else if (show_right_text)
    {
        float fs = meta_base * m.text_scale;
        std::string right = ui_ellipsize(g_ui_fonts.body, meta_base, opt.right_text,
                                         std::max(1.0f, right_text_w - m.space_2));
        ImVec2 rs = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0, right.c_str());
        float dx = row_x + hit_w - rs.x - m.space_2;
        dl->AddText(g_ui_fonts.body, fs, ImVec2(dx, draw_y + (row_h - rs.y) * 0.5f),
                    ui_with_alpha(current ? ui_accent_text_u32() : ui_text_muted_u32(), num_alpha), right.c_str());
    }

    if (show_quick_actions)
    {
        const float qa = appear * clampf(vis_hover, 0.0f, 1.0f);
        if (qa > 0.001f)
        {
            const UiIcon icons[3] = {UiIcon::Heart, UiIcon::MoveTop, UiIcon::QueueAdd};
            for (int q = 0; q < 3; ++q)
            {
                const ImVec2 bmin(quick_x0 + (float)q * (quick_btn_w + quick_gap),
                                  quick_y0);
                const ImVec2 bmax(bmin.x + quick_btn_w, bmin.y + quick_btn_h);
                const bool active_heart = q == 0 && quick_liked;
                if (active_heart)
                    dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.95f * qa), m.radius_sm);
                else if (quick_hov[q])
                    dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.10f * qa), m.radius_sm);
                const ImU32 qcol =
                    active_heart
                        ? ui_with_alpha(ui_col(ui_c().on_accent), qa)
                        : ui_with_alpha(quick_hov[q] ? ui_text_u32() : ui_text_dim_u32(), qa);
                const float icon_s = quick_btn_h * 0.52f;
                const float icon_t =
                    std::clamp(icon_s * 0.096f, 1.3f, 2.0f);
                ui_draw_icon(dl, icons[q],
                             ImVec2((bmin.x + bmax.x) * 0.5f,
                                    (bmin.y + bmax.y) * 0.5f),
                             icon_s, qcol, icon_t);
            }
        }
    }
    if (opt.progress >= 0.0f)
    {
        const float ratio = clampf(opt.progress, 0.0f, 1.0f);
        const float bar_y = draw_y + row_h - 2.0f * m.layout_scale;
        dl->AddRectFilled(ImVec2(text_x, bar_y), ImVec2(text_x + text_w, bar_y + 2.0f * m.layout_scale),
                          ui_overlay_u32(0.08f * appear), 1.0f);
        if (ratio > 0.0f)
            dl->AddRectFilled(ImVec2(text_x, bar_y), ImVec2(text_x + text_w * ratio, bar_y + 2.0f * m.layout_scale),
                              ui_accent_u32(0.85f * appear), 1.0f);
    }

    if (opt.show_context_menu)
    {
        const float action_x = row_x + hit_w + m.space_1;
        const ImVec2 m0(action_x, draw_y + (row_h - more_w) * 0.5f);
        const ImVec2 m1(m0.x + more_w, m0.y + more_w);
        if (more_hovered)
            dl->AddRectFilled(m0, m1, ui_accent_u32(0.10f * appear), m.radius_sm);
        const float icon_s = more_w * 0.52f;
        const float icon_t = std::clamp(icon_s * 0.096f, 1.3f, 2.0f);
        ui_draw_icon(dl, UiIcon::More,
                     ImVec2((m0.x + m1.x) * 0.5f, (m0.y + m1.y) * 0.5f),
                     icon_s,
                     ui_with_alpha(more_hovered ? ui_text_u32() : ui_text_muted_u32(),
                                   appear),
                     icon_t);
        if (more_clicked)
            ImGui::OpenPopup("TrackContextMenu");
    }

    if (show_delete_inline)
    {
        const float del_x = row_x + full_w - del_w - (m.space_1 + m.space_3);
        const float del_y = draw_y + (row_h - m.control_h) * 0.5f;
        if (ui_pill_button("row_delete", opt.delete_label ? opt.delete_label : "Delete",
                           UiIcon::Close, ImVec2(del_x, del_y),
                           ImVec2(del_w, m.control_h), false, appear, true))
        {
            // The caller owns the vector being iterated, so defer the erase
            // until the row loop finishes; mutating it here would dangle
            // `track` and the remaining rows.
            result.deleted = true;
            result.deleted_id = track.id;
        }
    }

    bool delete_requested = false;
    if (opt.show_context_menu)
        ui_track_context_menu(state, track, opt.show_delete, opt.show_download,
                              &result.download_requested, &result.download_remove,
                              &delete_requested);
    if (delete_requested)
    {
        result.deleted = true;
        result.deleted_id = track.id;
    }

    // ---- Vim row actions ------------------------------------------------
    result.activated = ui_kbd::row_activated(index);
    const ui_kbd::Action nav_action = ui_kbd::row_action(index);
    if (nav_action != ui_kbd::Action::None)
    {
        const bool local = track.id.rfind("local:", 0) == 0;
        switch (nav_action)
        {
        case ui_kbd::Action::Like:
            toggle_like(state, track);
            break;
        case ui_kbd::Action::Queue:
            queue_add_end(state, track);
            break;
        case ui_kbd::Action::Playlist:
            if (opt.show_context_menu)
            {
                g_menu_add_to_playlist = true;
                ImGui::OpenPopup("TrackContextMenu");
            }
            break;
        case ui_kbd::Action::Radio:
            if (!local)
                start_radio_from_track(state, track);
            break;
        case ui_kbd::Action::Album:
            if (!local)
                open_album_from_track(state, track);
            break;
        case ui_kbd::Action::Artist:
            if (!local)
                open_artist_from_track(state, track);
            break;
        case ui_kbd::Action::CopyLink:
            if (!local && !track.id.empty())
                ui_copy_to_clipboard("https://www.youtube.com/watch?v=" + track.id);
            break;
        case ui_kbd::Action::Download:
            if (opt.show_download)
                result.download_requested = true;
            break;
        case ui_kbd::Action::Delete:
            if (opt.show_delete)
            {
                result.deleted = true;
                result.deleted_id = track.id;
            }
            break;
        case ui_kbd::Action::Select:
            if (!state.selection_context.empty() && !track.id.empty())
            {
                if (state.selected_track_ids.count(track.id))
                    state.selected_track_ids.erase(track.id);
                else
                    state.selected_track_ids.insert(track.id);
                state.selection_anchor = track.id;
            }
            break;
        case ui_kbd::Action::MoveUp:
            if (opt.draggable)
                result.move_by = -1;
            break;
        case ui_kbd::Action::MoveDown:
            if (opt.draggable)
                result.move_by = 1;
            break;
        default:
            break;
        }
    }

    if (result.activated)
    {
        // Pages that play on a single click (queue, radio, YouTube, Stats)
        // consume this like a click; pages with the shared double-click path
        // get the play here.
        result.clicked = true;
        if (opt.auto_play_double_click && !result.deleted)
            ui_play_track(state, track, index);
    }

    // Play gesture. With the "single click plays" option on, a plain click
    // starts the track and the second half of a double click is ignored (the
    // first click already played it). Ctrl/Shift clicks stay selection-only.
    // Touch taps already play through the synthesized-click path.
    bool play_gesture;
    if (state.settings.single_click_play)
        play_gesture = result.clicked && !double_clicked && !result.ctrl_clicked &&
                       !result.shift_clicked;
    else
        play_gesture = double_clicked || (result.clicked && ui_touch_tap_recent());
    if (play_gesture && !result.deleted && opt.auto_play_double_click &&
        !result.activated)
        ui_play_track(state, track, index);
    if (artist_hovered && opt.artist_link && !meta_draw.empty() &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        if (!track.artist_id.empty() || !track.id.empty())
            open_artist_from_track(state, track);
        else
            open_artist_by_name(state, track.artist, "");
    }

    ImGui::SetCursorScreenPos(ImVec2(row_x, row_y + row_h + m.row_gap));
    ImGui::PopID();
    return result;
}

void ui_glow_separator(float width)
{
    const float band = std::max(ui_px(13.0f), 8.0f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    if (width <= 0.0f)
        width = ImGui::GetContentRegionAvail().x;

    const float level = ui_glow_level();
    if (width > 3.0f && level > 0.002f)
    {
        const bool light = ui_theme_is_light();
        ImVec4 tint = ui_backdrop_tint();
        // A touch of white makes the core read as emitted light rather than
        // paint. Skipped in day mode, where the tint already sits near white.
        if (!light)
        {
            tint.x += (1.0f - tint.x) * 0.16f;
            tint.y += (1.0f - tint.y) * 0.16f;
            tint.z += (1.0f - tint.z) * 0.16f;
        }

        // Day mode runs softer still: a saturated bloom over a light surface
        // reads heavier than the same alpha over black.
        const float theme_scale = light ? 0.34f : 0.42f;
        // Architectural anti-slop divider: crisp 1px gradient rule with only a
        // whisper of ambient softness instead of a heavy neon haze band.
        const float glow_peak = clampf(0.16f * level, 0.0f, 0.24f) * theme_scale;
        const float core_a = clampf(0.68f * level, 0.0f, 0.78f) * theme_scale;

        const float yc = p.y + band * 0.5f;
        const float th = std::max(1.0f, ui_px(1.0f));
        const float half_h = std::max(ui_px(2.5f), th * 2.0f);

        const float hold = std::min(width * 0.22f, ui_px(160.0f));
        const float x0 = p.x;
        const float xm = p.x + hold;
        const float x1 = p.x + width;

        ImDrawList *dl = ImGui::GetWindowDrawList();
        auto col = [&](float a) {
            return ImGui::GetColorU32(ImVec4(tint.x, tint.y, tint.z, a));
        };

        // Subtle baseline hairline across the full width for structural rhythm
        dl->AddLine(ImVec2(x0, yc), ImVec2(x1, yc),
                    ui_with_alpha(ui_border_u32(), light ? 0.45f : 0.42f), 1.0f);

        constexpr int kLayers = 4;
        const float sigma = std::max(1.0f, half_h * 0.55f);
        auto glow_at = [&](float d) {
            const float t = d / sigma;
            return glow_peak * std::exp(-t * t);
        };
        const ImU32 off = col(0.0f);
        float outer = 0.0f;
        for (int j = kLayers; j >= 1; --j)
        {
            const float hh = half_h * ((float)j / (float)kLayers);
            const float g = glow_at(hh);
            const float a_j = g - outer;
            outer = g;
            if (a_j <= 0.0005f)
                continue;
            const ImU32 a = col(a_j);
            dl->AddRectFilledMultiColor(ImVec2(x0, yc - hh), ImVec2(xm, yc + hh),
                                        a, a, a, a);
            dl->AddRectFilledMultiColor(ImVec2(xm, yc - hh), ImVec2(x1, yc + hh),
                                        a, off, off, a);
        }

        const ImU32 core = col(core_a);
        dl->AddRectFilledMultiColor(ImVec2(x0, yc - th * 0.5f), ImVec2(xm, yc + th * 0.5f),
                                    core, core, core, core);
        dl->AddRectFilledMultiColor(ImVec2(xm, yc - th * 0.5f), ImVec2(x1, yc + th * 0.5f),
                                    core, off, off, core);
    }

    ImGui::Dummy(ImVec2(0.0f, band));
}

bool ui_section_header(const char *title, const char *meta, const char *action)
{
    const UiMetrics &m = ui_m();
    bool clicked = false;
    ui_push_semibold(22.0f);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (meta && *meta)
    {
        ImGui::SameLine(0.0f, m.space_2);
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "%s", meta);
        ImGui::PopFont();
    }
    if (action && *action)
    {
        ImGui::SameLine();
        float bw = std::max(ImGui::CalcTextSize(action).x + m.space_4 * 2.0f, button_text_room(action));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - bw);
        clicked = ui_ghost_button(action, ImVec2(bw, m.control_h));
    }
    ui_glow_separator();
    return clicked;
}

static void push_button_style(bool primary, bool ghost)
{
    const UiColors &c = ui_c();
    if (primary)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, c.accent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, c.accent_hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, c.accent_active);
        ImGui::PushStyleColor(ImGuiCol_Text, c.on_accent);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    }
    else if (ghost)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ui_overlay_vec4(0.06f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, accent_alpha(g_accent, 0.18f));
        ImGui::PushStyleColor(ImGuiCol_Text, c.text_dim);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    }
    else
    {
        const bool light = ui_theme_is_light();
        ImGui::PushStyleColor(ImGuiCol_Button, light ? c.surface : ui_overlay_vec4(0.048f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ui_overlay_vec4(light ? 0.065f : 0.095f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, accent_alpha(g_accent, 0.18f));
        ImGui::PushStyleColor(ImGuiCol_Text, c.text);
        ImGui::PushStyleColor(ImGuiCol_Border, c.border);
    }
}

static float button_text_room(const char *label)
{
    return ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
}

bool ui_primary_button(const char *label, const ImVec2 &size)
{
    const UiMetrics &m = ui_m();
    ImVec2 sz = size;
    if (sz.x <= 0.0f)
        sz.x = ImGui::CalcTextSize(label).x + m.space_5 * 2.0f;
    else
        sz.x = std::max(sz.x, button_text_room(label));
    if (sz.y <= 0.0f)
        sz.y = m.button_h;
    push_button_style(true, false);
    bool clicked = ImGui::Button(label, sz);
    ImGui::PopStyleColor(5);
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_sm);
    return clicked || kb.activated;
}

bool ui_secondary_button(const char *label, const ImVec2 &size)
{
    const UiMetrics &m = ui_m();
    ImVec2 sz = size;
    if (sz.x <= 0.0f)
        sz.x = ImGui::CalcTextSize(label).x + m.space_4 * 2.0f;
    else
        sz.x = std::max(sz.x, button_text_room(label));
    if (sz.y <= 0.0f)
        sz.y = m.button_h;
    push_button_style(false, false);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radius_md);
    bool clicked = ImGui::Button(label, sz);
    if (ImGui::IsItemHovered())
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_md);
    return clicked || kb.activated;
}

bool ui_ghost_button(const char *label, const ImVec2 &size)
{
    const UiMetrics &m = ui_m();
    ImVec2 sz = size;
    if (sz.x <= 0.0f)
        sz.x = ImGui::CalcTextSize(label).x + m.space_4 * 2.0f;
    else
        sz.x = std::max(sz.x, button_text_room(label));
    if (sz.y <= 0.0f)
        sz.y = m.button_h;
    push_button_style(false, true);
    bool clicked = ImGui::Button(label, sz);
    ImGui::PopStyleColor(5);
    const ui_kbd::ItemResult kb = ui_kbd::item(m.radius_sm);
    return clicked || kb.activated;
}

void ui_empty_state(UiIcon icon, const char *title, const char *subtitle)
{
    const UiMetrics &m = ui_m();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImVec2 start = ImGui::GetCursorScreenPos();
    float cy = start.y + std::max(84.0f * m.layout_scale, avail.y * 0.30f);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 ic(start.x + avail.x * 0.5f, cy);
    const float badge_r = 32.0f * m.layout_scale;
    const bool light = ui_theme_is_light();
    dl->AddCircleFilled(ic, badge_r, ui_overlay_u32(light ? 0.045f : 0.040f), 40);
    dl->AddCircleFilled(ic, badge_r, ui_accent_u32(0.055f), 40);
    dl->AddCircle(ic, badge_r, ui_with_alpha(ui_border_u32(), 0.72f), 40, 1.0f);
    ui_draw_icon(dl, icon, ic, 30.0f * m.layout_scale,
                 ui_with_alpha(ui_accent_text_u32(), 0.78f), 1.5f);
    ui_push_medium(22.0f);
    ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - ts.x) * 0.5f, cy + badge_r + 16.0f * m.layout_scale));
    ImGui::TextColored(ui_c().text, "%s", title);
    ImGui::PopFont();
    if (subtitle && *subtitle)
    {
        ui_push_small();
        ImVec2 ss = ImGui::CalcTextSize(subtitle);
        ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - ss.x) * 0.5f, cy + badge_r + 46.0f * m.layout_scale));
        ImGui::TextColored(ui_c().text_muted, "%s", subtitle);
        ImGui::PopFont();
    }
}

// Inline error state for a tab/list that failed to load: error icon, a
// human-readable reason and a centered Retry button. Returns true in the
// frame the user presses Retry so the caller can re-trigger its fetch.
bool ui_error_state(const char *message, const char *retry_label)
{
    ui_empty_state(UiIcon::Close, "Something went wrong", message);
    const UiMetrics &m = ui_m();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const char *label = retry_label ? retry_label : "Retry";
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImVec2 btn(std::max(ts.x + m.space_6, m.control_h * 2.0f), m.control_h);
    ImGui::SetCursorScreenPos(ImVec2(
        ImGui::GetCursorScreenPos().x + (avail.x - btn.x) * 0.5f,
        ImGui::GetCursorScreenPos().y + m.space_5));
    return ui_ghost_button(label, btn);
}

// Centered guest/sign-in prompt. The caller routes the chosen action.
int ui_sign_in_state(const char *title, const char *subtitle,
                     const char *secondary_label)
{
    ui_empty_state(UiIcon::Artist, title, subtitle);
    const UiMetrics &m = ui_m();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const char *primary = "Sign in";
    const bool has_secondary = secondary_label && *secondary_label;

    ImVec2 ts = ImGui::CalcTextSize(primary);
    ImVec2 primary_btn(std::max(ts.x + m.space_6, m.control_h * 2.0f), m.control_h);
    ImVec2 secondary_btn{};
    if (has_secondary)
    {
        const ImVec2 ss = ImGui::CalcTextSize(secondary_label);
        secondary_btn = ImVec2(std::max(ss.x + m.space_6, m.control_h * 2.0f),
                               m.control_h);
    }
    const float total_w = primary_btn.x +
                          (has_secondary ? m.space_2 + secondary_btn.x : 0.0f);
    ImGui::SetCursorScreenPos(ImVec2(
        ImGui::GetCursorScreenPos().x + (avail.x - total_w) * 0.5f,
        ImGui::GetCursorScreenPos().y + m.space_5));

    int action = 0;
    if (ui_primary_button(primary, primary_btn))
        action = 1;
    if (has_secondary)
    {
        ImGui::SameLine(0.0f, m.space_2);
        if (ui_ghost_button(secondary_label, secondary_btn))
            action = 2;
    }
    return action;
}

// Animated variant of ui_empty_state for in-progress searches: breathing
// accent icon inside a rotating arc ring, with cycling dots on the subtitle.
// Requests a repaint every frame while visible, since the app renders dirty
// frames only.
void ui_searching_state(UiIcon icon, const char *title, const char *subtitle)
{
    if (!ui_animations_enabled())
    {
        ui_empty_state(icon, title, subtitle);
        return;
    }

    const UiMetrics &m = ui_m();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImVec2 start = ImGui::GetCursorScreenPos();
    float cy = start.y + std::max(80.0f * m.layout_scale, avail.y * 0.30f);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 centre(start.x + avail.x * 0.5f, cy);

    const double now = ImGui::GetTime();
    const float breathe = 0.5f + 0.5f * (float)std::sin(now * 1.9);
    const float icon_size = 42.0f * m.layout_scale;

    // Soft accent halo behind everything, pulsing with the icon.
    dl->AddCircleFilled(centre, icon_size * 1.05f, ui_accent_u32(0.05f + 0.05f * breathe), 64);

    // Faint full ring, with a bright arc orbiting it. The arc's span also
    // breathes so the orbit feels alive instead of metronome-flat.
    const float ring_r = icon_size * 0.8f;
    const float tau = 6.2831853f;
    const float a0 = (float)std::fmod(now * 2.1, 1.0) * tau;
    const float span = 0.22f + 0.38f * (0.5f - 0.5f * (float)std::cos(now * 1.3));
    dl->AddCircle(centre, ring_r, ui_with_alpha(ui_border_u32(), 0.55f), 64, 1.0f);
    dl->PathArcTo(centre, ring_r, a0, a0 + span * tau, 40);
    dl->PathStroke(ui_accent_u32(0.35f + 0.25f * breathe), 0, 2.2f * m.layout_scale);

    // Icon: gentle scale breathing and a tint that drifts toward the accent.
    const float scale = 1.0f + 0.06f * breathe;
    const ImU32 icon_col = ui_with_alpha(ui_accent_text_u32(), 0.65f + 0.35f * breathe);
    ui_draw_icon(dl, icon, centre, icon_size * scale, icon_col, 1.4f);

    ui_push_medium(24.0f);
    ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - ts.x) * 0.5f, cy + 52.0f * m.layout_scale));
    ImGui::TextColored(ui_c().text_dim, "%s", title);
    ImGui::PopFont();
    if (subtitle && *subtitle)
    {
        static const char *dot_phrases[] = {"", ".", "..", "..."};
        const int dots = (int)std::fmod(now * 2.2, 4.0);
        std::string s = std::string(subtitle) + dot_phrases[dots];
        ui_push_small();
        ImVec2 ss = ImGui::CalcTextSize(s.c_str());
        ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - ss.x) * 0.5f, cy + 84.0f * m.layout_scale));
        ImGui::TextColored(ui_c().text_muted, "%s", s.c_str());
        ImGui::PopFont();
    }

    ui_anim_request();
}

MediaCardResult ui_media_card(const char *id, const std::string &title, const std::string &meta,
                              const std::string &thumb_url, float width, float art_size,
                              bool circular, bool current, float alpha, int nav_index)
{
    MediaCardResult r;
    const UiMetrics &m = ui_m();
    const float title_base = 19.0f;
    const float meta_base = 16.0f;
    const float title_h = title_base * m.text_scale * 1.25f;
    const float meta_h = meta_base * m.text_scale * 1.25f;
    const float caption_h = title_h + (meta.empty() ? 0.0f : m.space_1 + meta_h);
    const float card_h = art_size + m.space_3 + caption_h + m.space_2;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    // The scroll edge is faded by ui_draw_scroll_edge_fades(); the card keeps
    // full opacity and only its reveal alpha applies.
    const float card_alpha = std::max(0.0f, std::min(1.0f, alpha));

    ImGui::InvisibleButton(id, ImVec2(width, card_h),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    if (nav_index >= 0)
        ui_kbd::hint_row(nav_index, pos, ImVec2(pos.x + width, pos.y + card_h));
    const bool nav_focused = nav_index >= 0 && ui_kbd::row_focused(nav_index);
    r.hovered = ImGui::IsItemHovered() || nav_focused;
    r.clicked = (r.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) ||
                (nav_index >= 0 && ui_kbd::row_activated(nav_index));
    r.double_clicked = r.hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    r.right_clicked = (r.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ||
                      (nav_index >= 0 && ui_kbd::row_menu_requested(nav_index));
    if (nav_index >= 0 && ui_kbd::row_scroll_requested(nav_index))
        ImGui::SetScrollHereY(0.5f);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float art_x = circular ? pos.x + (width - art_size) * 0.5f : pos.x;
    ImVec2 amin(art_x, pos.y);
    ImVec2 amax(art_x + art_size, pos.y + art_size);
    if (r.hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (r.hovered || current)
    {
        dl->AddRectFilled(ImVec2(pos.x - m.space_2, pos.y - m.space_2),
                          ImVec2(pos.x + width + m.space_2, pos.y + card_h + m.space_1),
                          current ? ui_accent_u32(0.095f * card_alpha)
                                  : (nav_focused ? ui_accent_u32(0.075f * card_alpha)
                                                 : ui_overlay_u32(0.040f * card_alpha)),
                          m.radius_lg);
    }
    if (nav_focused)
        ui_kbd::draw_ring(ImVec2(pos.x - m.space_2, pos.y - m.space_2),
                          ImVec2(pos.x + width + m.space_2, pos.y + card_h + m.space_1),
                          m.radius_lg);
    // Soft ambient shadow + crisp specular rim on media cover art
    const ImVec2 ac((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);
    if (circular)
        dl->AddCircleFilled(ImVec2(ac.x, ac.y + 4.0f * m.layout_scale), art_size * 0.49f,
                            IM_COL32(0, 0, 0, (int)((ui_theme_is_light() ? 36.0f : 92.0f) * card_alpha)), 48);
    else
        dl->AddRectFilled(ImVec2(amin.x + 1.0f, amin.y + 5.0f * m.layout_scale),
                          ImVec2(amax.x - 1.0f, amax.y + 6.0f * m.layout_scale),
                          IM_COL32(0, 0, 0, (int)((ui_theme_is_light() ? 36.0f : 95.0f) * card_alpha)),
                          m.radius_md + 1.0f);
    draw_art(dl, thumb_url, amin, amax, m.radius_md, circular, card_alpha);
    if (circular)
        dl->AddCircle(ac, art_size * 0.5f,
                      IM_COL32(255, 255, 255, (int)((ui_theme_is_light() ? 75.0f : 34.0f) * card_alpha)),
                      48, 1.0f);
    else
        dl->AddRect(amin, amax,
                    IM_COL32(255, 255, 255, (int)((ui_theme_is_light() ? 75.0f : 34.0f) * card_alpha)),
                    m.radius_md, 0, 1.0f);
    if (r.hovered)
    {
        const ImU32 scrim = IM_COL32(0, 0, 0, (int)(92.0f * card_alpha));
        if (circular)
            dl->AddCircleFilled(ac, art_size * 0.5f, scrim, 48);
        else
            dl->AddRectFilled(amin, amax, scrim, m.radius_md);
        const float play_r = std::min(art_size * 0.21f, 24.0f * m.layout_scale);
        dl->AddCircleFilled(ImVec2(ac.x, ac.y + 2.0f * m.layout_scale), play_r + 1.0f,
                            IM_COL32(0, 0, 0, (int)(95.0f * card_alpha)), 32);
        dl->AddCircleFilled(ac, play_r, ui_accent_u32(0.95f * card_alpha), 32);
        ui_draw_icon(dl, UiIcon::Play, ImVec2(ac.x + 1.5f * m.layout_scale, ac.y),
                     play_r * 0.92f, ui_with_alpha(ui_col(ui_c().on_accent), card_alpha), 1.6f);
    }

    const float tx = pos.x;
    const float tw = width;
    const float title_y = pos.y + art_size + m.space_3;
    std::string td = ui_ellipsize(g_ui_fonts.medium, title_base, title, tw);
    std::string md = ui_ellipsize(g_ui_fonts.body, meta_base, meta, tw);
    dl->PushClipRect(ImVec2(tx, title_y), ImVec2(tx + tw, title_y + caption_h), true);
    dl->AddText(g_ui_fonts.medium, title_base * m.text_scale, ImVec2(tx, title_y),
                ui_with_alpha(current ? ui_accent_text_u32() : ui_text_u32(), card_alpha),
                td.c_str());
    if (!meta.empty())
        dl->AddText(g_ui_fonts.body, meta_base * m.text_scale, ImVec2(tx, title_y + title_h + m.space_1),
                    ui_with_alpha(ui_text_dim_u32(), card_alpha), md.c_str());
    dl->PopClipRect();

    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + card_h + m.card_gap));
    return r;
}

// Choice menu for a track with several credited artists (e.g. a collaboration
// row). The primary credit reuses the track's artist_id; the rest resolve by
// name in the background.
void ui_artist_picker_popup(AppState &state, const char *popup_id,
                            const std::vector<std::string> &names,
                            const std::string &first_artist_id)
{
    if (names.size() < 2)
        return;
    const UiMetrics &m = ui_m();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(m.space_4, m.space_3 + 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ui_popup_bg());
    ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
    ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f * m.layout_scale, 0.0f),
                                        ImVec2(460.0f * m.layout_scale, FLT_MAX));
    if (ImGui::BeginPopup(popup_id))
    {
        ui_push_micro();
        ImGui::TextColored(ui_c().text_muted, "GO TO ARTIST");
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, m.space_1));
        for (size_t i = 0; i < names.size(); ++i)
        {
            ImGui::PushID((int)i);
            if (ui_menu_row(names[i].c_str(), UiIcon::Artist))
                open_artist_by_name(state, names[i],
                                    i == 0 ? first_artist_id : std::string());
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}
