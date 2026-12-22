#include "tasks.h"
#include "ui.h"
#include "ytdlp.h"
#include "texture.h"
#include "mpvplayer.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_theme.h"
#include "ui_notify.h"
#include <thread>
#include <algorithm>
#include <cctype>
#include <cstring>

// The Saved Albums tab shares the Radio/Stats motion design: one start stamp
// drives a header fade, a staggered spring-settle on each card and in_view()
// gating so cards below the fold animate only once scrolled into sight.
static float clamp01f(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

using AlbumsAnim = UiPageAnim;

// Album track rows usually carry no per-track artwork; the album header does.
// Bake the album cover into the tracks when they are loaded so the queue,
// auto-advance, notifications and the now-playing/lyrics surfaces all have it
// (clicking a row used to fall back at draw time, advancing did not).
static void apply_album_art(std::vector<Track> &tracks, const std::string &art)
{
    if (art.empty())
        return;
    for (Track &t : tracks)
        if (t.thumbnail_url.empty())
            t.thumbnail_url = art;
}


static void play_album_track(AppState &state, int index)
{
    if (index < 0 || index >= (int)state.album_tracks.size())
        return;
    const auto &t = state.album_tracks[index];
    state.current_title = t.title;
    state.current_artist = t.artist;
    state.current_thumbnail_url = t.thumbnail_url.empty() ? state.album_thumbnail_url : t.thumbnail_url;
    state.current_track_id = t.id;
    state.current_album_id = t.album_id.empty() ? state.album_browse_id : t.album_id;
    state.current_artist_id = t.artist_id;
    state.current_track_url = t.url;
    state.current_track_index = index;
    state.queue_replace_from_source = true;
    state.queue_replace_index = index;
    state.queue_replace_id = t.id;
    state.current_playlist_source = PlaylistSource::ALBUM;

    state.pending_play_url = playable_track_url(t.id, t.url);
    state.pending_play_title = t.title;
    state.pending_play_artist = t.artist;
    state.pending_play_thumbnail_url = state.current_thumbnail_url;
    state.pending_play_duration_sec = t.duration_sec;
    state.pending_video_id = t.id;
    state.pending_video_url = playable_track_url(t.id, t.url);
    state.pending_manual_play = true;
    state.loading = true;
    state.loading_seq.fetch_add(1, std::memory_order_relaxed);
}

static void start_album_download(AppState &state, const std::string &browse_id)
{
    if (browse_id.empty() || state.album_tracks.empty())
        return;
    if (state.album_downloading.exchange(true))
        return;

    std::vector<std::string> ids;
    ids.reserve(state.album_tracks.size());
    for (const auto &t : state.album_tracks)
        if (!t.id.empty())
            ids.push_back(t.id);

    if (ids.empty())
    {
        state.album_downloading = false;
        return;
    }

    state.album_download_browse_id = browse_id;
    state.album_download_done = 0;
    state.album_download_total = (int)ids.size();

    tasks::spawn("album-download", [&state, ids]() {
        int done = 0;
        for (const auto &id : ids)
        {
            if (find_cached_audio_path(id).empty())
                get_cached_audio_path(id);
            g_downloads_dirty = true;
            state.album_download_done = ++done;
            state.repaint_requested = true;
        }
        g_downloads_dirty = true;
        state.album_downloading = false;
        state.repaint_requested = true;
    });
}

// Background album fetch shared by open_album_view and the Retry button on
// the inline error state. Publishes to the album_* fields on completion.
static void fetch_album_into(AppState &state, const std::string &browse_id)
{
    Album album;
    if (fetch_album(browse_id, album))
    {
        prefetch_urls_for(album.tracks, album.tracks.size());
        save_album_cache(album);
        std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
        state.album_browse_id = album.browse_id.empty() ? browse_id : album.browse_id;
        state.album_title = album.title;
        state.album_artist = album.artist;
        state.album_artist_id = album.artist_id;
        if (state.album_artist_id.empty())
            for (const Track &tr : album.tracks)
                if (!tr.artist_id.empty()) { state.album_artist_id = tr.artist_id; break; }
        state.album_year = album.year;
        state.album_duration = album.duration;
        state.album_description = album.description;
        state.album_thumbnail_url = album.thumbnail_url;
        state.album_tracks = std::move(album.tracks);
        apply_album_art(state.album_tracks, state.album_thumbnail_url);
        state.album_failed = false;
        state.album_error_msg.clear();
        state.repaint_requested = true;
    }
    else
    {
        BackendError err = take_backend_error();
        std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
        // Only flag the failure when there's nothing to show; a stale cached
        // album on screen just gets the toast.
        if (state.album_tracks.empty() && err)
        {
            state.album_failed = true;
            state.album_error_msg = backend_error_user_message(err);
            ui_notify_backend_error(err);
        }
        state.repaint_requested = true;
    }
    {
        std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
        state.album_loading = false;
    }
}

void open_album_view(AppState &state, const std::string &browse_id)
{
    if (browse_id.empty())
        return;
    if (state.current_tab == Tab::Album && state.album_browse_id == browse_id)
        return;
    std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
    state.album_return_tab = state.current_tab;
    state.album_return_source = state.current_playlist_source;
    if (state.album_return_source == PlaylistSource::PLAYLIST)
        state.album_return_playlist_index = state.selected_playlist_index;
    else
        state.album_return_playlist_index = -1;

    state.album_browse_id = browse_id;
    state.album_title.clear();
    state.album_artist.clear();
    state.album_artist_id.clear();
    state.album_year.clear();
    state.album_duration.clear();
    state.album_description.clear();
    state.album_thumbnail_url.clear();
    state.album_tracks.clear();

    // Show the cached album instantly when we've opened it before; the
    // background refresh below updates it silently.
    Album cached;
    bool had_cache = load_album_cache(browse_id, cached);
    if (had_cache)
    {
        state.album_browse_id = cached.browse_id.empty() ? browse_id : cached.browse_id;
        state.album_title = cached.title;
        state.album_artist = cached.artist;
        state.album_artist_id = cached.artist_id;
        if (state.album_artist_id.empty())
            for (const Track &tr : cached.tracks)
                if (!tr.artist_id.empty()) { state.album_artist_id = tr.artist_id; break; }
        state.album_year = cached.year;
        state.album_duration = cached.duration;
        state.album_description = cached.description;
        state.album_thumbnail_url = cached.thumbnail_url;
        state.album_tracks = std::move(cached.tracks);
        apply_album_art(state.album_tracks, state.album_thumbnail_url);
        prefetch_urls_for(state.album_tracks, state.album_tracks.size());
    }
    state.album_loading = !had_cache;
    state.album_failed = false;
    state.album_error_msg.clear();
    state.current_tab = Tab::Album;
    state.current_playlist_source = PlaylistSource::ALBUM;
    ui_history_navigate_current(state);

    tasks::spawn("album-fetch", [&state, browse_id]() {
        fetch_album_into(state, browse_id);
    });
}

void open_album_from_track(AppState &state, const Track &track)
{
    std::lock_guard<std::recursive_mutex> state_lock(state.album_mutex);
    if (!track.album_id.empty())
    {
        if (!track.album.empty() && track.album != state.album_title)
            state.album_title = track.album;
        open_album_view(state, track.album_id);
        return;
    }
    if (track.id.empty())
        return;

    state.album_return_tab = state.current_tab;
    state.album_return_source = state.current_playlist_source;
    if (state.album_return_source == PlaylistSource::PLAYLIST)
        state.album_return_playlist_index = state.selected_playlist_index;
    else
        state.album_return_playlist_index = -1;

    state.album_browse_id.clear();
    state.album_title = track.album;
    state.album_artist = track.artist;
    state.album_artist_id = track.artist_id;
    state.album_year.clear();
    state.album_duration.clear();
    state.album_description.clear();
    state.album_thumbnail_url = track.thumbnail_url;
    state.album_tracks.clear();
    state.album_loading = true;
    state.current_tab = Tab::Album;
    state.current_playlist_source = PlaylistSource::ALBUM;
    ui_history_navigate_current(state);

    tasks::spawn("album-open", [&state, track]() {
        std::string bid, bname;
        if (fetch_album_for_track(track.id, bid, bname))
        {
            if (!bname.empty())
            {
                std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
                state.album_title = bname;
            }
            Album album;
            if (fetch_album(bid, album))
            {
                prefetch_urls_for(album.tracks, album.tracks.size());
                save_album_cache(album);
                std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
                state.album_browse_id = album.browse_id.empty() ? bid : album.browse_id;
                if (album.title.empty() && !bname.empty())
                    state.album_title = bname;
                else if (!album.title.empty())
                    state.album_title = album.title;
                if (album.artist.empty())
                    state.album_artist = album.artist.empty() ? track.artist : album.artist;
                else
                    state.album_artist = album.artist;
                state.album_artist_id = album.artist_id.empty() ? state.album_artist_id : album.artist_id;
                if (state.album_artist_id.empty())
                    for (const Track &tr : album.tracks)
                        if (!tr.artist_id.empty()) { state.album_artist_id = tr.artist_id; break; }
                state.album_year = album.year;
                state.album_duration = album.duration;
                state.album_description = album.description;
                if (album.thumbnail_url.empty())
                    state.album_thumbnail_url = track.thumbnail_url;
                else
                    state.album_thumbnail_url = album.thumbnail_url;
                state.album_tracks = std::move(album.tracks);
                apply_album_art(state.album_tracks, state.album_thumbnail_url);
                state.album_failed = false;
                state.album_error_msg.clear();
            }
        }
        else
        {
            std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
            // Only flag the failure when there's nothing to show; a stale
            // cached album on screen just gets the toast.
            if (state.album_tracks.empty())
            {
                BackendError err = take_backend_error();
                if (err)
                {
                    state.album_failed = true;
                    state.album_error_msg = backend_error_user_message(err);
                    ui_notify_backend_error(err);
                }
            }
        }
        {
            std::lock_guard<std::recursive_mutex> lock(state.album_mutex);
            state.album_loading = false;
            state.repaint_requested = true;
        }
    });
}

void close_album_view(AppState &state)
{
    Tab ret = state.album_return_tab;
    state.current_tab = ret;
    if (ret == Tab::Playlists)
    {
        state.current_playlist_source = PlaylistSource::PLAYLIST;
        if (state.album_return_playlist_index >= 0 && state.album_return_playlist_index < (int)state.playlists.size())
            state.selected_playlist_index = state.album_return_playlist_index;
    }
    else if (ret == Tab::Albums)
        state.current_playlist_source = state.album_return_source;
    else
        state.current_playlist_source = playlist_source_for_tab(ret);
    ui_history_navigate_current(state);
}

static void save_current_album(AppState &state)
{
    if (state.album_browse_id.empty())
        return;
    SavedAlbum a;
    a.browse_id = state.album_browse_id;
    a.title = state.album_title.empty() ? "Unknown Album" : state.album_title;
    a.artist = state.album_artist;
    a.year = state.album_year;
    a.duration = state.album_duration;
    a.thumbnail_url = state.album_thumbnail_url;
    a.track_count = (int)state.album_tracks.size();
    save_album(state, a);
}

static void refresh_saved_album_metadata(AppState &state)
{
    if (state.album_loading || state.album_browse_id.empty() || !is_album_saved(state, state.album_browse_id))
        return;
    for (auto &a : state.saved_albums)
    {
        if (a.browse_id != state.album_browse_id)
            continue;
        bool changed = false;
        if (!state.album_title.empty() && a.title != state.album_title) { a.title = state.album_title; changed = true; }
        if (!state.album_artist.empty() && a.artist != state.album_artist) { a.artist = state.album_artist; changed = true; }
        if (!state.album_year.empty() && a.year != state.album_year) { a.year = state.album_year; changed = true; }
        if (!state.album_duration.empty() && a.duration != state.album_duration) { a.duration = state.album_duration; changed = true; }
        if (!state.album_thumbnail_url.empty() && a.thumbnail_url != state.album_thumbnail_url) { a.thumbnail_url = state.album_thumbnail_url; changed = true; }
        if (!state.album_tracks.empty() && a.track_count != (int)state.album_tracks.size()) { a.track_count = (int)state.album_tracks.size(); changed = true; }
        if (changed)
            save_saved_albums(state.saved_albums);
        break;
    }
}

void draw_albums_panel(AppState &state)
{
    const UiMetrics &m = ui_m();

    const double now = ImGui::GetTime();
    static uint64_t s_last_epoch = (uint64_t)-1;
    static double s_start = 0.0;
    if (s_last_epoch != ui_page_epoch())
        s_start = now; // replay when the tab reappears
    s_last_epoch = ui_page_epoch();
    if (s_start <= 0.0)
        s_start = now;
    AlbumsAnim anim;
    anim.now = now;
    anim.start = s_start;
    if (ui_animations_enabled() &&
        (float)(anim.now - anim.start) < ui_anim_delay(1.0f) + ui_anim_duration(0.9f))
        ui_anim_request();

    {
        const ImVec2 p = ImGui::GetCursorPos();
        const float t = anim.stagger(0.0f, 0.45f);
        const float off = (1.0f - t) * ui_anim_offset(10.0f);
        ImGui::SetCursorPosY(p.y + off);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, t);
        ui_section_header("Saved Albums", (std::to_string(state.saved_albums.size()) + (state.saved_albums.size() == 1 ? " album" : " albums")).c_str());
        ImGui::PopStyleVar();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - off);
    }

    if (state.saved_albums.empty())
    {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim.stagger(0.08f, 0.5f));
        ui_empty_state(UiIcon::Album, "No saved albums", "Save an album from any track or album page");
        ImGui::PopStyleVar();
        return;
    }

    ImGui::BeginChild("SavedAlbumsScroll", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ui_scroll_top_begin();

    const float gap = m.card_gap;
    const float available = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, (int)((available + gap) / (180.0f * m.layout_scale + gap)));
    cols = std::min(cols, 6);
    const float col_w = (available - gap * (cols - 1)) / cols;
    const float art = std::min(col_w, 210.0f * m.layout_scale);
    auto kbd_grid = ui_kbd::list_begin("saved_albums", (int)state.saved_albums.size(),
                                       art + 96.0f * m.layout_scale, cols);

    int remove_index = -1;
    for (int i = 0; i < (int)state.saved_albums.size(); ++i)
    {
        const SavedAlbum &album = state.saved_albums[i];
        const int col = i % cols;
        if (col == 0 && i > 0)
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
        if (col > 0)
            ImGui::SameLine(0.0f, gap);

        ImGui::PushID(i);
        std::string meta = album.artist;
        if (!album.year.empty())
            meta += (meta.empty() ? "" : "  ·  ") + album.year;
        if (album.track_count > 0)
            meta += (meta.empty() ? "" : "  ·  ") + std::to_string(album.track_count) + " tracks";

        // Spring-settle: ease-out-back lifts the card slightly past its rest
        // position before it lands, and in_view keeps off-screen rows still.
        const float t = anim.pop(0.05f + (float)i * 0.035f, 0.5f) * anim.in_view(ImGui::GetCursorScreenPos().y, 110.0f);
        const float off = (1.0f - t) * ui_anim_offset(14.0f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + off);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, clamp01f(t));
        MediaCardResult r = ui_media_card("##album_card", album.title.empty() ? "Unknown Album" : album.title,
                                          meta, album.thumbnail_url, col_w, art, false, false,
                                          1.0f, i);
        ImGui::PopStyleVar();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - off);
        if (r.clicked && !r.double_clicked)
            open_album_view(state, album.browse_id);
        if (r.right_clicked)
            ImGui::OpenPopup("##album_ctx");
        if (ImGui::BeginPopup("##album_ctx"))
        {
            if (ImGui::MenuItem("Open album"))
                open_album_view(state, album.browse_id);
            if (ImGui::MenuItem("Remove from saved"))
                remove_index = i;
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_4));
    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();

    if (remove_index >= 0 && remove_index < (int)state.saved_albums.size())
        remove_saved_album(state, state.saved_albums[remove_index].browse_id);
}

static std::vector<std::string> album_wrap_description(ImFont *font, float base_size,
                                                       const std::string &text,
                                                       float max_width)
{
    std::vector<std::string> lines;
    std::string cur;
    size_t i = 0;
    while (i < text.size())
    {
        while (i < text.size() && std::isspace((unsigned char)text[i]))
            ++i;
        if (i >= text.size())
            break;
        size_t j = i;
        while (j < text.size() && !std::isspace((unsigned char)text[j]))
            ++j;
        std::string word = text.substr(i, j - i);
        i = j;
        std::string cand = cur.empty() ? word : cur + " " + word;
        if (!cur.empty() && ui_measure_width(font, base_size, cand) > max_width)
        {
            lines.push_back(std::move(cur));
            cur = std::move(word);
        }
        else
        {
            cur = std::move(cand);
        }
    }
    if (!cur.empty())
        lines.push_back(std::move(cur));
    return lines;
}

void draw_album_panel(AppState &state)
{
    std::lock_guard<std::recursive_mutex> album_lock(state.album_mutex);
    const UiMetrics &m = ui_m();
    refresh_saved_album_metadata(state);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("AlbumScroll", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    smooth_scroll_child();
    ui_scroll_top_begin();

    const float art = std::min(170.0f * m.layout_scale, ImGui::GetContentRegionAvail().x * 0.34f);
    const ImVec2 hero_pos = ImGui::GetCursorScreenPos();
    TextureInfo ti = state.album_thumbnail_url.empty() ? TextureInfo{} : texture_info(state.album_thumbnail_url);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (ti.id)
    {
        float u0, v0, u1, v1;
        cover_uv(ti, art, art, u0, v0, u1, v1);
        dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, hero_pos, ImVec2(hero_pos.x + art, hero_pos.y + art),
                            ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32_WHITE, m.radius_md);
    }
    else
    {
        dl->AddRectFilled(hero_pos, ImVec2(hero_pos.x + art, hero_pos.y + art),
                          ImGui::GetColorU32(ui_c().surface_hover), m.radius_md);
        ui_draw_icon(dl, UiIcon::Album, ImVec2(hero_pos.x + art * 0.5f, hero_pos.y + art * 0.5f),
                     art * 0.28f, ui_text_muted_u32(), 1.4f);
    }

    const float text_x = hero_pos.x + art + m.space_5;
    const float text_w = std::max(80.0f, hero_pos.x + ImGui::GetContentRegionAvail().x - text_x);
    float y = hero_pos.y + m.space_1;
    ui_push_micro();
    ImGui::SetCursorScreenPos(ImVec2(text_x, y));
    ImGui::TextColored(ui_c().accent_text, "ALBUM");
    ImGui::PopFont();
    y += 22.0f * m.text_scale;

    std::string title = state.album_title.empty() ? (state.album_loading ? "Loading album..." : "Unknown Album") : state.album_title;
    title = ui_ellipsize(g_ui_fonts.semibold, 34.0f, title, text_w);
    dl->AddText(g_ui_fonts.semibold, 34.0f * m.text_scale, ImVec2(text_x, y), ui_text_u32(), title.c_str());
    y += 34.0f * m.text_scale * 1.25f + m.space_1;

    bool album_artist_clicked = false;
    bool album_artist_hovered = false;
    std::string artist = state.album_artist.empty() ? "Unknown Artist" : state.album_artist;
    artist = ui_ellipsize(g_ui_fonts.medium, 20.0f, artist, text_w);
    const float artist_fs = 20.0f * m.text_scale;
    const ImVec2 artist_size = g_ui_fonts.medium->CalcTextSizeA(
        artist_fs, FLT_MAX, 0.0f, artist.c_str());
    const ImVec2 artist_min(text_x, y);
    const ImVec2 artist_max(artist_min.x + artist_size.x, artist_min.y + artist_size.y);
    if (!state.album_artist.empty())
    {
        const ImVec2 clip_min = dl->GetClipRectMin();
        const ImVec2 clip_max = dl->GetClipRectMax();
        const bool visible = artist_max.y >= clip_min.y && artist_min.y <= clip_max.y &&
                             artist_max.x >= clip_min.x && artist_min.x <= clip_max.x;
        album_artist_hovered = visible && ImGui::IsWindowHovered() &&
                               ImGui::IsMouseHoveringRect(artist_min, artist_max);
        album_artist_clicked = album_artist_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    }
    if (album_artist_hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    {
        const ImU32 acol =
            state.album_artist.empty()
                ? ui_text_dim_u32()
                : (album_artist_hovered
                       ? ui_with_alpha(ui_accent_text_u32(), 0.98f)
                       : ui_with_alpha(ui_text_u32(), 0.86f));
        dl->AddText(g_ui_fonts.medium, artist_fs, artist_min, acol, artist.c_str());
        if (album_artist_hovered)
        {
            const float uy = artist_min.y + artist_size.y - ui_px(0.5f);
            dl->AddLine(ImVec2(artist_min.x, uy), ImVec2(artist_max.x, uy),
                        ui_accent_text_u32(), std::max(1.0f, ui_px(1.2f)));
        }
    }
    y += artist_fs * 1.25f + m.space_1;

    std::string meta;
    if (!state.album_year.empty())
        meta += state.album_year;
    if (!state.album_tracks.empty())
        meta += (meta.empty() ? "" : "  ·  ") + std::to_string(state.album_tracks.size()) + " tracks";
    else if (state.album_loading)
        meta += (meta.empty() ? "" : "  ·  ") + std::string("Loading...");
    if (!state.album_duration.empty())
        meta += (meta.empty() ? "" : "  ·  ") + state.album_duration;
    meta = ui_ellipsize(g_ui_fonts.body, 16.0f, meta, text_w);
    dl->AddText(g_ui_fonts.body, 16.0f * m.text_scale, ImVec2(text_x, y), ui_text_muted_u32(), meta.c_str());
    y += 16.0f * m.text_scale * 1.25f + m.space_3;

    ImGui::SetCursorScreenPos(ImVec2(text_x, y));
    const ImVec2 row_pos = ImGui::GetCursorScreenPos();
    const float bh = m.button_h;
    float bx = row_pos.x;
    if (ui_pill_button("album_play", "Play all", UiIcon::Play, ImVec2(bx, row_pos.y),
                       ImVec2(0.0f, bh), true, 1.0f, !state.album_tracks.empty()))
        play_album_track(state, 0);
    bx = ImGui::GetItemRectMax().x + m.space_2;

    if (!state.album_browse_id.empty())
    {
        const bool saved = is_album_saved(state, state.album_browse_id);
        if (ui_pill_button("album_save", saved ? "Saved" : "Save album",
                           saved ? UiIcon::Check : UiIcon::Album,
                           ImVec2(bx, row_pos.y), ImVec2(0.0f, bh), false, 1.0f, true))
        {
            if (saved)
                remove_saved_album(state, state.album_browse_id);
            else
                save_current_album(state);
        }
        bx = ImGui::GetItemRectMax().x + m.space_2;

        if (!state.album_tracks.empty())
        {
            bool downloading_this = state.album_downloading && state.album_download_browse_id == state.album_browse_id;

            // How much of this album is already on disk. Cheap enough to
            // recheck per frame: one opendir scan per track over the cache
            // dir, and it keeps the label honest when tracks are added or
            // deleted outside this page.
            int cached_count = 0;
            for (const auto &t : state.album_tracks)
                if (!t.id.empty() && !find_cached_audio_path(t.id).empty())
                    ++cached_count;

            std::string label;
            bool is_delete = false;
            if (downloading_this)
            {
                label = "Downloading " + std::to_string(state.album_download_done.load()) + "/" +
                        std::to_string(state.album_download_total.load());
            }
            else if (cached_count == (int)state.album_tracks.size())
            {
                label = "Delete download";
                is_delete = true;
            }
            else if (cached_count > 0)
            {
                label = "Download (" + std::to_string(cached_count) + "/" +
                        std::to_string(state.album_tracks.size()) + ")";
            }
            else
            {
                label = "Download";
            }

            // Deleting the whole album's downloads is destructive enough to
            // want a second click: arm on the first press, disarm elsewhere.
            static std::string s_delete_armed_id;
            if (is_delete && s_delete_armed_id != state.album_browse_id)
                label = "Delete download?";
            if (ui_pill_button("album_download", label.c_str(),
                               downloading_this ? UiIcon::Download
                                                : (is_delete ? UiIcon::Close : UiIcon::Download),
                               ImVec2(bx, row_pos.y), ImVec2(0.0f, bh), false, 1.0f,
                               !downloading_this))
            {
                if (is_delete)
                {
                    if (s_delete_armed_id == state.album_browse_id)
                    {
                        for (const auto &t : state.album_tracks)
                            if (!t.id.empty() && !find_cached_audio_path(t.id).empty())
                                delete_downloaded_track(state, t.id);
                        s_delete_armed_id.clear();
                    }
                    else
                    {
                        s_delete_armed_id = state.album_browse_id;
                    }
                }
                else if (!downloading_this)
                {
                    s_delete_armed_id.clear();
                    start_album_download(state, state.album_browse_id);
                }
            }
            if (!downloading_this && !is_delete)
                s_delete_armed_id.clear();
        }
    }

    const float hero_bottom = std::max(hero_pos.y + art, y + m.button_h) + m.space_5;
    ImGui::SetCursorScreenPos(ImVec2(hero_pos.x, hero_bottom));

    if (!state.album_description.empty())
    {
        static std::string s_desc_album;
        static bool s_desc_expanded = false;
        if (s_desc_album != state.album_browse_id)
        {
            s_desc_album = state.album_browse_id;
            s_desc_expanded = false;
        }
        const float desc_avail = ImGui::GetContentRegionAvail().x;
        const float card_w = std::min(desc_avail, 760.0f * m.layout_scale);
        const float card_pad = 12.0f * m.layout_scale;
        const float body_base = 14.5f;
        const float body_fs = body_base * m.text_scale;
        const float line_h = body_fs * 1.46f;
        const float inner_w = std::max(1.0f, card_w - card_pad * 2.0f);
        const std::vector<std::string> all_lines =
            album_wrap_description(g_ui_fonts.body, body_base,
                                   state.album_description, inner_w);
        const bool can_expand = all_lines.size() > 3;
        std::vector<std::string> lines;
        if (s_desc_expanded || !can_expand)
            lines = all_lines;
        else
        {
            lines.assign(all_lines.begin(), all_lines.begin() + 3);
            if (!lines.empty())
                lines.back() = ui_ellipsize(g_ui_fonts.body, body_base,
                                            lines.back() + " \xE2\x80\xA6", inner_w);
        }
        const bool has_toggle = can_expand;
        const float toggle_fs = 13.0f * m.text_scale;
        const float toggle_line =
            g_ui_fonts.medium->CalcTextSizeA(toggle_fs, FLT_MAX, 0.0f, "Show more").y;
        const float toggle_gap = 3.0f * m.layout_scale;
        const float card_h = card_pad * 2.0f + (float)lines.size() * line_h +
                             (has_toggle ? toggle_gap + toggle_line : 0.0f);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 card_max(origin.x + card_w, origin.y + card_h);
        ImGui::Dummy(ImVec2(card_w, card_h));
        dl->AddRectFilled(origin, card_max, ui_overlay_u32(0.03f), m.radius_sm);
        dl->AddRect(origin, card_max, ui_overlay_u32(0.05f), m.radius_sm, 0, 1.0f);
        const ImU32 body_col = ui_with_alpha(ui_text_u32(), 0.76f);
        float ty = origin.y + card_pad;
        for (const std::string &line : lines)
        {
            dl->AddText(g_ui_fonts.body, body_fs, ImVec2(origin.x + card_pad, ty),
                        body_col, line.c_str());
            ty += line_h;
        }
        if (has_toggle)
        {
            const char *toggle_label = s_desc_expanded ? "Show less" : "Read more";
            const float toggle_w = g_ui_fonts.medium->CalcTextSizeA(
                toggle_fs, FLT_MAX, 0.0f, toggle_label).x;
            const ImVec2 lmin(origin.x + card_pad, ty + toggle_gap);
            const ImVec2 lmax(lmin.x + toggle_w, lmin.y + toggle_line);
            const ImVec2 clip_min = dl->GetClipRectMin();
            const ImVec2 clip_max = dl->GetClipRectMax();
            const bool visible = lmax.y >= clip_min.y && lmin.y <= clip_max.y &&
                                 lmax.x >= clip_min.x && lmin.x <= clip_max.x;
            const bool hovered = visible && ImGui::IsWindowHovered() &&
                                 ImGui::IsMouseHoveringRect(lmin, lmax);
            if (hovered)
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                dl->AddLine(ImVec2(lmin.x, lmax.y - ui_px(0.5f)),
                            ImVec2(lmax.x, lmax.y - ui_px(0.5f)),
                            ui_accent_text_u32(), std::max(1.0f, ui_px(1.1f)));
            }
            dl->AddText(g_ui_fonts.medium, toggle_fs, lmin,
                        hovered ? ui_accent_text_u32()
                                : ui_with_alpha(ui_accent_text_u32(), 0.86f),
                        toggle_label);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                s_desc_expanded = !s_desc_expanded;
                state.repaint_requested = true;
            }
        }
        ImGui::Dummy(ImVec2(0.0f, 14.0f * m.layout_scale));
    }

    if (state.album_tracks.empty())
    {
        if (state.album_loading)
            ui_empty_state(UiIcon::Album, "Loading album", "Fetching tracks");
        else if (state.album_failed)
        {
            if (ui_error_state(state.album_error_msg.empty()
                                   ? "Couldn't load this album."
                                   : state.album_error_msg.c_str()))
            {
                // Re-run the same background fetch open_album_view uses.
                state.album_failed = false;
                state.album_loading = true;
                state.repaint_requested = true;
                tasks::spawn([&state, id = state.album_browse_id]() {
                    fetch_album_into(state, id);
                });
            }
        }
        else
            ui_empty_state(UiIcon::Album, "No playable tracks", "This album has no tracks available");
        ui_draw_scroll_edge_fades(0.0f);
        ImGui::EndChild();
        if (album_artist_clicked)
        {
            if (!state.album_artist_id.empty())
                open_artist_view(state, state.album_artist_id, state.album_artist);
            else if (!state.album_tracks.empty())
            {
                Track t = state.album_tracks.front();
                t.artist = state.album_artist;
                open_artist_from_track(state, t);
            }
            else
                open_artist_by_name(state, state.album_artist, "");
        }
        return;
    }

    const std::string reveal_key = std::string("album:") + state.album_browse_id;
    const double reveal_start = ui_anim_track_list_reveal(reveal_key.c_str(), state.album_tracks);
    const float row_pitch = ui_track_row_pitch(ui_elem("list_thumb", 44.0f));
    auto kbd_list = ui_kbd::list_begin("album_tracks", (int)state.album_tracks.size(),
                                       row_pitch, 1);
    ImGuiListClipper clipper;
    clipper.Begin((int)state.album_tracks.size(), row_pitch);
    ui_kbd::list_include(clipper);
    while (clipper.Step())
    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
    {
        TrackRowOptions opt;
        opt.show_rank = true;
        opt.rank = state.album_tracks[i].track_number > 0 ? state.album_tracks[i].track_number : i + 1;
        opt.show_duration = true;
        opt.art_size = ui_elem("list_thumb", 44.0f);
        opt.reveal_start = reveal_start;
        // Stagger from the first visible row; see ui_reveal_base().
        opt.reveal_index = std::max(0, i - clipper.DisplayStart);
        // Keep the duration column clear of the floating back-to-top button
        // and make the artist subtitle a clickable link.
        opt.right_pad = 60.0f * m.layout_scale;
        opt.artist_link = true;
        Track row = state.album_tracks[i];
        // Album tracks from the backend carry no per-track art, so use the
        // album cover for every row (and keep it even if a stale per-track
        // url slipped through).
        if (!state.album_thumbnail_url.empty())
            row.thumbnail_url = state.album_thumbnail_url;
        ui_track_row(state, row, i, opt);
    }
    ImGui::Dummy(ImVec2(0.0f, m.space_4));
    ui_draw_scroll_edge_fades(0.0f);
    ImGui::EndChild();
    if (album_artist_clicked)
    {
        if (!state.album_artist_id.empty())
            open_artist_view(state, state.album_artist_id, state.album_artist);
        else if (!state.album_tracks.empty())
        {
            Track t = state.album_tracks.front();
            t.artist = state.album_artist;
            open_artist_from_track(state, t);
        }
        else
            open_artist_by_name(state, state.album_artist, "");
    }
}
