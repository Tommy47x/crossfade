#include "tasks.h"
#include "ui.h"
#include "ytdlp.h"
#include "texture.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_theme.h"
#include "ui_notify.h"
#include <thread>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <ctime>
#include <mutex>

// The Saved Artists tab mirrors the Radio/Stats motion design: one start
// stamp drives a header fade, a staggered spring-settle on each card and
// in_view() gating so cards below the fold animate only once scrolled in.
static float clamp01f(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

using ArtistsAnim = UiPageAnim;

// ui_anim_track_list_reveal() restarts whenever the row count changes, so
// "Load 5 more songs" re-animates the entire list. Keep the base start across
// a pure append (same ids in the same order, longer list) and give only the
// new tail a fresh, slower stagger so the five rows land one after another.
struct ArtistSongReveal
{
    double start = -1.0;        // base reveal (whole-list entrance)
    double append_start = -1.0; // reveal for rows appended by "load more"
    int append_from = 0;        // first index using append_start
};

static ArtistSongReveal artist_song_reveal(const std::string &artist_key,
                                           const std::vector<Track> &rows)
{
    static std::string s_key;
    static std::vector<std::string> s_ids;
    static double s_start = -1.0;
    static double s_append_start = -1.0;
    static int s_append_from = 0;
    static uint64_t s_epoch = (uint64_t)-1;

    ArtistSongReveal out;
    if (!ui_animations_enabled() || rows.empty())
        return out;

    const uint64_t epoch = ui_page_epoch();
    const double now = ImGui::GetTime();
    bool reset = s_start < 0.0 || s_epoch != epoch || s_key != artist_key ||
                 rows.size() < s_ids.size();
    if (!reset)
    {
        for (size_t i = 0; i < s_ids.size(); ++i)
        {
            if (rows[i].id != s_ids[i])
            {
                reset = true;
                break;
            }
        }
    }

    if (reset)
    {
        s_start = now;
        s_append_start = -1.0;
        s_append_from = (int)rows.size();
        s_key = artist_key;
        s_epoch = epoch;
    }
    else if (rows.size() > s_ids.size())
    {
        s_append_from = (int)s_ids.size();
        s_append_start = now;
    }

    s_ids.clear();
    s_ids.reserve(rows.size());
    for (const Track &t : rows)
        s_ids.push_back(t.id);

    const double dur = (double)ui_anim_duration(0.22f);
    const double append_span = 4.0 * (double)ui_anim_delay(0.045f);
    if (now - s_start < dur + (double)ui_anim_delay(0.09f) + 0.03 ||
        (s_append_start > 0.0 && now - s_append_start < dur + append_span + 0.03))
        ui_anim_request();

    out.start = s_start;
    out.append_start = s_append_start;
    out.append_from = s_append_from;
    return out;
}


static void apply_artist(AppState &state, const ArtistInfo &artist)
{
    std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
    state.artist_browse_id = artist.browse_id;
    state.artist_name = artist.name;
    state.artist_description = artist.description;
    state.artist_subscribers = artist.subscribers;
    state.artist_monthly_listeners = artist.monthly_listeners;
    state.artist_thumbnail_url = artist.thumbnail_url;
    state.artist_songs = artist.songs;
    state.artist_songs_browse_id = artist.songs_browse_id;
    state.artist_songs_offset = (int)artist.songs.size();
    state.artist_songs_has_more = !artist.songs_browse_id.empty();
    state.artist_songs_loading = false;
    state.artist_albums.clear();
    for (const auto &a : artist.albums)
    {
        SavedAlbum album;
        album.browse_id = a.browse_id;
        album.title = a.title;
        album.artist = artist.name;
        album.year = a.year;
        album.thumbnail_url = a.thumbnail_url;
        state.artist_albums.push_back(std::move(album));
    }
    state.artist_related.clear();
    for (const auto &r : artist.related)
    {
        SavedArtist a;
        a.browse_id = r.browse_id;
        a.name = r.name;
        a.thumbnail_url = r.thumbnail_url;
        a.subscribers = r.subscribers;
        state.artist_related.push_back(std::move(a));
    }
}

static void play_artist_track(AppState &state, int index)
{
    if (index < 0 || index >= (int)state.artist_songs.size())
        return;
    const auto &t = state.artist_songs[index];
    state.current_title = t.title;
    state.current_artist = t.artist;
    state.current_thumbnail_url = t.thumbnail_url.empty() ? state.artist_thumbnail_url : t.thumbnail_url;
    state.current_track_id = t.id;
    state.current_album_id = t.album_id;
    state.current_artist_id = t.artist_id.empty() ? state.artist_browse_id : t.artist_id;
    state.current_track_url = t.url;
    state.current_track_index = index;
    state.queue_replace_from_source = true;
    state.queue_replace_index = index;
    state.queue_replace_id = t.id;
    state.current_playlist_source = PlaylistSource::ARTIST;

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

// Background artist fetch shared by open_artist_view and the Retry button on
// the inline error state. Publishes to the artist_* fields on completion.
static void fetch_artist_into(AppState &state, const std::string &browse_id)
{
    ArtistInfo artist;
    if (fetch_artist(browse_id, artist))
    {
        prefetch_urls_for(artist.songs, 5);

        std::vector<Track> songs_snapshot;
        {
            std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
            const bool same_artist = state.artist_browse_id == browse_id ||
                                     state.artist_browse_id == artist.browse_id;
            const std::vector<Track> previous = same_artist ? state.artist_songs
                                                             : std::vector<Track>{};
            const int previous_offset = state.artist_songs_offset;
            const bool previous_has_more = state.artist_songs_has_more;

            apply_artist(state, artist);

            // A background refresh publishes only the header's top songs. If
            // the user already expanded this artist, keep those extra rows.
            if (same_artist && !previous.empty())
            {
                for (const Track &old : previous)
                {
                    if (old.id.empty())
                        continue;
                    const bool exists = std::any_of(
                        state.artist_songs.begin(), state.artist_songs.end(),
                        [&](const Track &t) { return t.id == old.id; });
                    if (!exists)
                        state.artist_songs.push_back(old);
                }
                state.artist_songs_offset =
                    std::max((int)artist.songs.size(), previous_offset);
                state.artist_songs_has_more =
                    !state.artist_songs_browse_id.empty() && previous_has_more;
            }

            state.artist_failed = false;
            state.artist_error_msg.clear();
            songs_snapshot = state.artist_songs;
        }

        // Cache file I/O stays outside the lock: the draw must not wait on
        // the disk.
        ArtistInfo cached = artist;
        cached.songs = std::move(songs_snapshot);
        save_artist_cache(cached);
    }
    else
    {
        BackendError err = take_backend_error();
        BackendError notify_err;
        {
            std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
            // Only flag the failure when there's nothing to show; a stale
            // cached artist on screen just gets the toast.
            if (state.artist_songs.empty() && state.artist_albums.empty() && err)
            {
                state.artist_failed = true;
                state.artist_error_msg = backend_error_user_message(err);
                notify_err = err;
            }
        }
        if (notify_err)
            ui_notify_backend_error(notify_err);
    }
    {
        std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
        state.artist_loading = false;
        state.repaint_requested = true;
    }
}

// Pull the next five songs from the artist's full songs shelf. The backend
// caches the full list, so repeated clicks are cheap.
static void load_more_artist_songs(AppState &state, const std::string &artist_id,
                                   const std::string &browse_id, int offset)
{
    std::vector<Track> more;
    const bool ok = fetch_artist_songs(browse_id, offset, 5, more);

    std::vector<Track> songs_snapshot;
    bool added_any = false;
    BackendError notify_err;
    {
        std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
        if (state.artist_browse_id != artist_id ||
            state.artist_songs_browse_id != browse_id)
            return; // the user navigated to another artist while this was loading
        if (ok)
        {
            int added = 0;
            for (const Track &t : more)
            {
                if (t.id.empty())
                    continue;
                const bool exists = std::any_of(
                    state.artist_songs.begin(), state.artist_songs.end(),
                    [&](const Track &existing) { return existing.id == t.id; });
                if (!exists)
                {
                    state.artist_songs.push_back(t);
                    ++added;
                }
            }
            state.artist_songs_offset = offset + (int)more.size();
            if ((int)more.size() < 5)
                state.artist_songs_has_more = false;
            added_any = added > 0;
            songs_snapshot = state.artist_songs;
        }
        else
        {
            notify_err = take_backend_error();
        }
        state.artist_songs_loading = false;
        state.repaint_requested = true;
    }

    if (notify_err)
        ui_notify_backend_error(notify_err);

    if (ok)
    {
        if (added_any)
            prefetch_urls_for(more, more.size());

        ArtistInfo cached;
        if (load_artist_cache(artist_id, cached))
        {
            cached.songs = std::move(songs_snapshot);
            save_artist_cache(cached);
        }
    }
}

void open_artist_view(AppState &state, std::string browse_id,
                      std::string display_name, bool record_back)
{
    if (browse_id.empty())
        return;

    std::vector<Track> prefetch_songs;
    {
        std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
        if (state.current_tab == Tab::Artist && state.artist_browse_id == browse_id)
            return;

        const bool from_artist = state.current_tab == Tab::Artist;
        if (record_back && from_artist && !state.artist_browse_id.empty() &&
            state.artist_browse_id != browse_id &&
            (state.artist_back.empty() ||
             state.artist_back.back().first != state.artist_browse_id))
        {
            // "Fans also like" drill-down: remember the page we are leaving so
            // Back can return to it. The actors passed by the caller may alias
            // artist_related, which is cleared below, hence the copies.
            state.artist_back.emplace_back(state.artist_browse_id,
                                           state.artist_name);
        }
        if (!from_artist)
        {
            // A fresh artist chain starts outside the artist view; the old
            // return tab (and any drill-down entries) no longer apply.
            state.artist_back.clear();
            state.artist_return_tab = state.current_tab;
            state.artist_return_source = state.current_playlist_source;
            if (state.artist_return_source == PlaylistSource::PLAYLIST)
                state.artist_return_playlist_index = state.selected_playlist_index;
            else
                state.artist_return_playlist_index = -1;
        }

        state.artist_browse_id = browse_id;
        state.artist_name = display_name;
        state.artist_description.clear();
        state.artist_subscribers.clear();
        state.artist_monthly_listeners.clear();
        state.artist_thumbnail_url.clear();
        state.artist_songs.clear();
        state.artist_albums.clear();
        state.artist_related.clear();
        state.artist_songs_browse_id.clear();
        state.artist_songs_offset = 0;
        state.artist_songs_has_more = false;
        state.artist_songs_loading = false;

        ArtistInfo cached;
        bool had_cache = load_artist_cache(browse_id, cached);
        if (had_cache)
        {
            apply_artist(state, cached);
            prefetch_songs = state.artist_songs;
            if (!display_name.empty())
                state.artist_name = display_name;
        }
        state.artist_loading = !had_cache;
        state.artist_failed = false;
        state.artist_error_msg.clear();
        state.current_tab = Tab::Artist;
        state.current_playlist_source = PlaylistSource::ARTIST;
        ui_history_navigate_current(state);
    }

    if (!prefetch_songs.empty())
        prefetch_urls_for(prefetch_songs, 5);

    tasks::spawn("artist-fetch", [&state, browse_id]() {
        fetch_artist_into(state, browse_id);
    });
}

void open_artist_from_track(AppState &state, const Track &track)
{
    if (!track.artist_id.empty())
    {
        open_artist_view(state, track.artist_id, track.artist);
        return;
    }
    if (track.id.empty())
        return;

    {
        std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
        state.artist_return_tab = state.current_tab;
        state.artist_return_source = state.current_playlist_source;
        if (state.artist_return_source == PlaylistSource::PLAYLIST)
            state.artist_return_playlist_index = state.selected_playlist_index;
        else
            state.artist_return_playlist_index = -1;

        state.artist_browse_id.clear();
        state.artist_name = track.artist;
        state.artist_description.clear();
        state.artist_subscribers.clear();
        state.artist_monthly_listeners.clear();
        state.artist_thumbnail_url = track.thumbnail_url;
        state.artist_songs.clear();
        state.artist_albums.clear();
        state.artist_related.clear();
        state.artist_songs_browse_id.clear();
        state.artist_songs_offset = 0;
        state.artist_songs_has_more = false;
        state.artist_songs_loading = false;
        state.artist_loading = true;
        state.artist_failed = false;
        state.artist_error_msg.clear();
        state.current_tab = Tab::Artist;
        state.current_playlist_source = PlaylistSource::ARTIST;
        ui_history_navigate_current(state);
    }

    tasks::spawn("artist-open", [&state, track]() {
        std::string artist_id, artist_name;
        if (fetch_artist_for_track(track.id, artist_id, artist_name))
        {
            ArtistInfo cached;
            std::vector<Track> prefetch_songs;
            {
                std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
                state.artist_browse_id = artist_id;
                if (!artist_name.empty())
                    state.artist_name = artist_name;
                if (load_artist_cache(artist_id, cached))
                {
                    apply_artist(state, cached);
                    prefetch_songs = state.artist_songs;
                }
            }
            if (!prefetch_songs.empty())
                prefetch_urls_for(prefetch_songs, 5);

            ArtistInfo artist;
            if (fetch_artist(artist_id, artist))
            {
                prefetch_urls_for(artist.songs, 5);
                save_artist_cache(artist);
                std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
                apply_artist(state, artist);
            }
            else
            {
                BackendError err = take_backend_error();
                BackendError notify_err;
                {
                    std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
                    if (err)
                    {
                        state.artist_failed = state.artist_songs.empty() &&
                                              state.artist_albums.empty();
                        state.artist_error_msg = backend_error_user_message(err);
                        notify_err = err;
                    }
                }
                if (notify_err)
                    ui_notify_backend_error(notify_err);
            }
        }
        else
        {
            BackendError err = take_backend_error();
            BackendError notify_err;
            {
                std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
                if (err)
                {
                    state.artist_failed = state.artist_songs.empty() &&
                                          state.artist_albums.empty();
                    state.artist_error_msg = backend_error_user_message(err);
                    notify_err = err;
                }
            }
            if (notify_err)
                ui_notify_backend_error(notify_err);
        }
        {
            std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
            state.artist_loading = false;
            state.repaint_requested = true;
        }
    });
}

namespace
{
std::mutex g_artist_open_mutex;
std::string g_artist_open_id;
std::string g_artist_open_name;
} // namespace

void open_artist_by_name(AppState &state, const std::string &name,
                         const std::string &fallback_id)
{
    if (name.empty())
        return;
    if (!fallback_id.empty())
    {
        open_artist_view(state, fallback_id, name);
        return;
    }
    tasks::spawn("artist-lookup", [&state, name]() {
        const std::vector<ArtistSummary> results = fetch_artist_search(name);
        auto lower = [](std::string s) {
            for (char &c : s)
                c = (char)std::tolower((unsigned char)c);
            return s;
        };
        const std::string want = lower(name);
        std::string id, display;
        for (const ArtistSummary &a : results)
        {
            if (lower(a.name) == want)
            {
                id = a.browse_id;
                display = a.name;
                break;
            }
        }
        if (id.empty() && !results.empty())
        {
            id = results.front().browse_id;
            display = results.front().name;
        }
        if (id.empty())
        {
            ui_notify(UiNotifyType::Warning, "Artist not found", name, 5.0f);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(g_artist_open_mutex);
            g_artist_open_id = id;
            g_artist_open_name = display;
        }
        state.repaint_requested = true;
    });
}

void ui_artist_open_tick(AppState &state)
{
    std::string id, name;
    {
        std::lock_guard<std::mutex> lock(g_artist_open_mutex);
        if (g_artist_open_id.empty())
            return;
        id.swap(g_artist_open_id);
        name.swap(g_artist_open_name);
    }
    open_artist_view(state, id, name);
}

void close_artist_view(AppState &state)
{
    Tab ret = state.artist_return_tab;
    state.current_tab = ret;
    if (ret == Tab::Playlists)
    {
        state.current_playlist_source = PlaylistSource::PLAYLIST;
        if (state.artist_return_playlist_index >= 0 &&
            state.artist_return_playlist_index < (int)state.playlists.size())
            state.selected_playlist_index = state.artist_return_playlist_index;
    }
    else if (ret == Tab::Artists || ret == Tab::Albums)
        state.current_playlist_source = state.artist_return_source;
    else
        state.current_playlist_source = playlist_source_for_tab(ret);
    ui_history_navigate_current(state);
}

static SavedArtist artist_from_summary(const ArtistSummary &s)
{
    SavedArtist a;
    a.browse_id = s.browse_id;
    a.name = s.name;
    a.thumbnail_url = s.thumbnail_url;
    a.subscribers = s.subscribers;
    return a;
}

static void save_current_artist(AppState &state)
{
    std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
    if (state.artist_browse_id.empty())
        return;
    SavedArtist a;
    a.browse_id = state.artist_browse_id;
    a.name = state.artist_name.empty() ? "Unknown Artist" : state.artist_name;
    a.thumbnail_url = state.artist_thumbnail_url;
    a.subscribers = state.artist_subscribers;
    a.monthly_listeners = state.artist_monthly_listeners;
    save_artist(state, a);
}

static void refresh_saved_artist_metadata(AppState &state)
{
    std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
    if (state.artist_loading || state.artist_browse_id.empty() || !is_artist_saved(state, state.artist_browse_id))
        return;
    for (auto &a : state.saved_artists)
    {
        if (a.browse_id != state.artist_browse_id)
            continue;
        bool changed = false;
        if (!state.artist_name.empty() && a.name != state.artist_name) { a.name = state.artist_name; changed = true; }
        if (!state.artist_thumbnail_url.empty() && a.thumbnail_url != state.artist_thumbnail_url) { a.thumbnail_url = state.artist_thumbnail_url; changed = true; }
        if (!state.artist_subscribers.empty() && a.subscribers != state.artist_subscribers) { a.subscribers = state.artist_subscribers; changed = true; }
        if (!state.artist_monthly_listeners.empty() && a.monthly_listeners != state.artist_monthly_listeners) { a.monthly_listeners = state.artist_monthly_listeners; changed = true; }
        if (changed)
            save_saved_artists(state.saved_artists);
        break;
    }
}

// Listening snapshot for the Artists tab: total scrobbles, library size and a
// 14-day play graph, reusing the play log the Stats page already aggregates.
static void draw_listening_card(AppState &state)
{
    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = 118.0f * ls;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p.x + w, p.y + h);
    dl->AddRectFilled(p, p1,
                      ui_overlay_u32(state.settings.day_mode ? 0.03f : 0.045f),
                      m.radius_md);
    dl->AddRect(p, p1, ui_border_u32(), m.radius_md, 0, 1.0f);

    ui_push_micro();
    dl->AddText(g_ui_fonts.body, 16.0f * m.text_scale, ImVec2(p.x + m.space_4, p.y + m.space_3),
                ui_text_muted_u32(), "SCROBBLES");
    ImGui::PopFont();

    char total[32];
    std::snprintf(total, sizeof(total), "%d", state.stats.total_plays);
    dl->AddText(g_ui_fonts.semibold, 32.0f * m.text_scale,
                ImVec2(p.x + m.space_4, p.y + m.space_3 + 18.0f * m.text_scale),
                ui_text_u32(), total);

    char detail[160];
    std::snprintf(detail, sizeof(detail), "%d songs  ·  %d artists  ·  %d day streak",
                  state.stats.unique_songs, state.stats.unique_artists,
                  state.stats.streak_days);
    ui_push_small();
    dl->AddText(g_ui_fonts.body, 15.0f * m.text_scale,
                ImVec2(p.x + m.space_4, p1.y - m.space_4 - 16.0f * m.text_scale),
                ui_text_dim_u32(), detail);
    ImGui::PopFont();

    // 14-day bars.
    int daily[14] = {0};
    const int64_t today = (int64_t)time(nullptr) / 86400;
    for (const PlayEvent &ev : state.play_log)
    {
        const int back = (int)(today - ev.ts / 86400);
        if (back >= 0 && back < 14)
            daily[13 - back]++;
    }
    int peak = 1;
    for (int v : daily)
        peak = std::max(peak, v);
    const float chart_x = p.x + std::max(210.0f * ls, w * 0.38f);
    const float chart_r = p1.x - m.space_4;
    const float chart_w = std::max(60.0f, chart_r - chart_x);
    const float bar_gap = 3.0f * ls;
    const float bar_w = std::max(2.0f, (chart_w - bar_gap * 13.0f) / 14.0f);
    const float base_y = p1.y - m.space_4 - 4.0f * ls;
    const float max_h = h - m.space_3 * 2.0f - 8.0f * ls;
    for (int i = 0; i < 14; ++i)
    {
        const float bh = std::max(2.0f, (float)daily[i] / (float)peak * max_h);
        const ImVec2 b0(chart_x + i * (bar_w + bar_gap), base_y - bh);
        const ImVec2 b1(b0.x + bar_w, base_y);
        const bool today_bar = (i == 13);
        dl->AddRectFilled(b0, b1,
                          today_bar ? ui_accent_u32(0.95f) : ui_accent_u32(0.42f),
                          std::min(3.0f * ls, bar_w * 0.5f));
    }
    ImGui::Dummy(ImVec2(w, h));
    ImGui::Dummy(ImVec2(0.0f, m.space_4));
}

void draw_artists_panel(AppState &state)
{    const UiMetrics &m = ui_m();
    const bool searching = state.artist_search_active;
    // The display list is a full copy (or per-item string conversion while
    // searching); rebuilt every frame it's pure waste. Memoize on the cheap
    // things that can change it.
    static std::vector<SavedArtist> s_display;
    static bool s_searching = false;
    static size_t s_saved_size = 0;
    static const std::vector<ArtistSummary> *s_results_ptr = nullptr;
    static size_t s_results_size = 0;
    auto results = std::atomic_load(&state.artist_search_results);
    const bool stale = searching != s_searching ||
                       s_saved_size != state.saved_artists.size() ||
                       s_results_ptr != results.get() ||
                       (results && s_results_size != results->size());
    if (stale)
    {
        s_searching = searching;
        s_saved_size = state.saved_artists.size();
        s_results_ptr = results.get();
        s_results_size = results ? results->size() : 0;
        s_display.clear();
        if (searching)
        {
            if (results)
                for (const auto &r : *results)
                    s_display.push_back(artist_from_summary(r));
        }
        else
        {
            s_display = state.saved_artists;
        }
    }
    const std::vector<SavedArtist> &display = s_display;

    std::string meta = std::to_string(display.size()) + (display.size() == 1 ? " artist" : " artists");

    const double now = ImGui::GetTime();
    static uint64_t s_last_epoch = (uint64_t)-1;
    static double s_start = 0.0;
    if (s_last_epoch != ui_page_epoch())
        s_start = now; // replay when the tab reappears
    s_last_epoch = ui_page_epoch();
    if (s_start <= 0.0)
        s_start = now;
    ArtistsAnim anim;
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
        ui_section_header(searching ? "Artist Search" : "Saved Artists", meta.c_str());
        ImGui::PopStyleVar();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - off);
    }

    if (!searching)
        draw_listening_card(state);

    if (display.empty())
    {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim.stagger(0.08f, 0.5f));
        if (searching && state.artist_search_loading)
            ui_searching_state(UiIcon::Artist, "Searching artists", "Looking across YouTube Music");
        else if (searching)
            ui_empty_state(UiIcon::Search, "No artists found", "Try a different name");
        else
            ui_empty_state(UiIcon::Artist, "No saved artists", "Save artists from any track or artist page");
        ImGui::PopStyleVar();
        return;
    }

    ImGui::BeginChild("ArtistsScroll", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ui_scroll_top_begin();

    const float gap = m.card_gap;
    const float available = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, (int)((available + gap) / (150.0f * m.layout_scale + gap)));
    cols = std::min(cols, 6);
    const float col_w = (available - gap * (cols - 1)) / cols;
    const float art = std::min(col_w, 190.0f * m.layout_scale);
    auto kbd_grid = ui_kbd::list_begin("saved_artists", (int)display.size(),
                                       art + 96.0f * m.layout_scale, cols);

    for (int i = 0; i < (int)display.size(); ++i)
    {
        const SavedArtist &artist = display[i];
        const int col = i % cols;
        if (col == 0 && i > 0)
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
        if (col > 0)
            ImGui::SameLine(0.0f, gap);

        ImGui::PushID(i);
        std::string sub = artist.subscribers.empty() ? artist.monthly_listeners : artist.subscribers;
        if (sub.empty())
            sub = "Artist";
        // The gallery doubles as a listening summary: local play counts win
        // over the public subscriber number when we have them.
        for (const auto &kv : state.stats.top_artists)
        {
            if (kv.first == artist.name && kv.second > 0)
            {
                sub = std::to_string(kv.second) + (kv.second == 1 ? " play" : " plays");
                break;
            }
        }
        // Spring-settle: ease-out-back lifts the card slightly past its rest
        // position before it lands, and in_view keeps off-screen rows still.
        const float t = anim.pop(0.05f + (float)i * 0.035f, 0.5f) * anim.in_view(ImGui::GetCursorScreenPos().y, 110.0f);
        const float off = (1.0f - t) * ui_anim_offset(14.0f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + off);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, clamp01f(t));
        MediaCardResult r = ui_media_card("##artist_card", artist.name.empty() ? "Unknown Artist" : artist.name,
                                          sub, artist.thumbnail_url, col_w, art, true, false,
                                          1.0f, i);
        ImGui::PopStyleVar();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - off);
        if (r.clicked && !r.double_clicked)
            open_artist_view(state, artist.browse_id, artist.name);
        if (r.right_clicked)
            ImGui::OpenPopup("##artist_ctx");
        if (ImGui::BeginPopup("##artist_ctx"))
        {
            if (ImGui::MenuItem("Open artist"))
                open_artist_view(state, artist.browse_id, artist.name);
            const bool saved = is_artist_saved(state, artist.browse_id);
            if (ImGui::MenuItem(saved ? "Remove from saved" : "Save artist"))
            {
                if (saved)
                    remove_saved_artist(state, artist.browse_id);
                else
                    save_artist(state, artist);
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_4));
    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();
}

namespace
{
std::string artist_trim_copy(const std::string &in)
{
    size_t a = 0, b = in.size();
    while (a < b && std::isspace((unsigned char)in[a]))
        ++a;
    while (b > a && std::isspace((unsigned char)in[b - 1]))
        --b;
    return in.substr(a, b - a);
}

std::string artist_lower_copy(std::string s)
{
    for (char &c : s)
        c = (char)std::tolower((unsigned char)c);
    return s;
}

bool artist_ends_with(const std::string &s, const std::string &suffix)
{
    return suffix.size() <= s.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// YouTube metadata sometimes arrives with its unit already attached
// ("2.24M subscribers", "72.2M monthly audience"). Strip the label so the
// caller adds one canonical unit instead of repeating it.
std::string artist_stat_value(std::string raw)
{
    static const char *const labels[] = {
        "monthly audience", "monthly listeners", "monthly listener",
        "subscribers", "subscriber", "listeners", "listener",
        "audience", "monthly"};
    raw = artist_trim_copy(raw);
    bool changed = true;
    while (changed && !raw.empty())
    {
        changed = false;
        raw = artist_trim_copy(raw);
        const std::string lower = artist_lower_copy(raw);
        for (const char *label : labels)
        {
            const std::string suffix(label);
            if (!artist_ends_with(lower, suffix))
                continue;
            const size_t cut = raw.size() - suffix.size();
            if (cut > 0)
            {
                const char prev = raw[cut - 1];
                if (!(std::isspace((unsigned char)prev) || prev == ',' ||
                      prev == '.' || prev == '-' || prev == '('))
                    continue;
            }
            raw.resize(cut);
            raw = artist_trim_copy(raw);
            changed = true;
            break;
        }
        while (!raw.empty())
        {
            const char c = raw.back();
            if (std::isspace((unsigned char)c) || c == ',' || c == '-' ||
                c == ':' || c == '.' || c == '(')
                raw.pop_back();
            else
                break;
        }
        raw = artist_trim_copy(raw);
    }
    return raw;
}

std::string artist_stat_text(const std::string &raw, const char *unit)
{
    const std::string value = artist_stat_value(raw);
    if (value.empty())
        return "";
    return value + " " + unit;
}

std::string artist_short_audience(const std::string &raw)
{
    const std::string trimmed = artist_trim_copy(raw);
    if (trimmed.empty())
        return "";
    const std::string lower = artist_lower_copy(trimmed);
    const std::string value = artist_stat_value(trimmed);
    if (value.empty())
        return trimmed;
    if (lower.find("monthly") != std::string::npos)
        return value + " monthly";
    if (lower.find("subscriber") != std::string::npos)
        return value + " subscribers";
    return trimmed;
}

// Pick a column count that keeps rows evenly filled instead of leaving a
// lopsided orphan row (10 related artists -> 5 + 5, not 6 + 4).
int artist_balanced_cols(int count, int max_cols)
{
    if (count <= 0 || max_cols <= 0)
        return 1;
    const int limit = std::min(count, max_cols);
    if (count <= limit)
        return std::max(1, limit);
    int best = limit;
    int best_cost = (1 << 30);
    for (int c = limit; c >= 1; --c)
    {
        const int rows = (count + c - 1) / c;
        const int last = count - (rows - 1) * c;
        const int waste = c - last;
        const int cost = rows * 1000 + waste * 10 + (limit - c);
        if (cost < best_cost)
        {
            best_cost = cost;
            best = c;
        }
    }
    return std::max(1, best);
}

std::string artist_collapse_whitespace(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    bool pending_space = false;
    for (unsigned char c : in)
    {
        if (std::isspace(c))
        {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space)
        {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back((char)c);
    }
    return out;
}

std::vector<std::string> artist_wrap_lines(ImFont *font, float base_size,
                                           const std::string &text, float max_width)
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

// Append an ellipsis at a word boundary, dropping whole trailing words when
// the ellipsis would push the line past the card width.
std::string artist_ellipsize_word(ImFont *font, float base_size, std::string line,
                                  float max_width)
{
    const std::string ellipsis = " \xE2\x80\xA6";
    while (!line.empty())
    {
        const std::string cand = line + ellipsis;
        if (ui_measure_width(font, base_size, cand) <= max_width)
            return cand;
        const size_t sp = line.find_last_of(' ');
        if (sp == std::string::npos)
            break;
        line.erase(sp);
        while (!line.empty() && line.back() == ' ')
            line.pop_back();
    }
    return ui_ellipsize(font, base_size, line, max_width);
}

std::unordered_map<ImGuiID, float> g_artist_card_hover;
float artist_card_hover_value(ImGuiID id, bool hovered)
{
    ui_prune_hover_map(g_artist_card_hover);
    float &h = g_artist_card_hover[id];
    const float target = hovered ? 1.0f : 0.0f;
    if (!ui_animations_enabled())
    {
        h = target;
        return h;
    }
    h = ui_anim_approach(h, target, 16.0f);
    if (std::fabs(h - target) > 0.002f)
        ui_anim_request();
    return h;
}

// Local Artist-page cards: circular avatars for "Fans also like", rounded
// square covers for Albums & Singles. Both get the same subtle hover lift,
// ring tint and hand cursor; covers also show a quiet play badge.
MediaCardResult artist_media_card(const char *id, const std::string &title,
                                  const std::string &meta, const std::string &thumb_url,
                                  const std::string &scope, float width, float art_size,
                                  bool circular, bool show_play_badge, float alpha,
                                  int nav_index)
{
    MediaCardResult r;
    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;
    const float title_base = 19.0f;
    const float meta_base = 16.0f;
    const float title_h = title_base * m.text_scale * 1.25f;
    const float meta_h = meta_base * m.text_scale * 1.25f;
    const float caption_h = title_h + (meta.empty() ? 0.0f : m.space_1 + meta_h);
    const float card_h = art_size + m.space_3 + caption_h + m.space_2;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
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

    const float ht = artist_card_hover_value(ImGui::GetItemID(), r.hovered || nav_focused);
    const float lift = ht * 3.0f * ls;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (r.hovered || nav_focused)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    const float art_x = circular ? pos.x + (width - art_size) * 0.5f : pos.x;
    const ImVec2 amin(art_x, pos.y - lift);
    const ImVec2 amax(art_x + art_size, pos.y - lift + art_size);
    const ImVec2 ac((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);

    if (ht > 0.001f)
    {
        dl->AddRectFilled(ImVec2(pos.x - m.space_2, pos.y - m.space_2 - lift),
                          ImVec2(pos.x + width + m.space_2, pos.y + card_h + m.space_1 - lift),
                          ui_overlay_u32(0.036f * ht * card_alpha), m.radius_lg);
    }
    ui_draw_cover(dl, thumb_url, amin, amax,
                  circular ? art_size * 0.5f : m.radius_md, card_alpha,
                  circular ? UiIcon::Artist : UiIcon::Album, scope.c_str());
    if (circular)
    {
        dl->AddCircle(ac, art_size * 0.5f, ui_overlay_u32(0.11f * card_alpha), 64, 1.0f);
        if (ht > 0.01f)
        {
            dl->AddCircle(ac, art_size * 0.5f + 2.0f * ls,
                          ui_accent_u32(0.10f * ht * card_alpha), 64, 2.5f);
            dl->AddCircle(ac, art_size * 0.5f + 1.0f * ls,
                          ui_accent_u32(0.55f * ht * card_alpha), 64, 1.3f);
        }
    }
    else if (ht > 0.01f)
    {
        dl->AddRect(amin, amax, ui_accent_u32(0.55f * ht * card_alpha),
                    m.radius_md, 0, 1.4f);
    }

    if (show_play_badge && ht > 0.01f)
    {
        const float ba = ht * card_alpha;
        dl->AddRectFilled(amin, amax, IM_COL32(0, 0, 0, (int)(92.0f * ba)),
                          circular ? art_size * 0.5f : m.radius_md);
        const float play_r = std::min(art_size * 0.19f, 22.0f * ls);
        dl->AddCircleFilled(ac, play_r + 1.0f, IM_COL32(0, 0, 0, (int)(85.0f * ba)), 32);
        dl->AddCircleFilled(ac, play_r, ui_accent_u32(0.95f * ba), 32);
        ui_draw_icon(dl, UiIcon::Play, ImVec2(ac.x + 1.5f * ls, ac.y), play_r * 0.92f,
                     ui_with_alpha(ui_col(ui_c().on_accent), ba), 1.6f);
    }

    const float tx = pos.x;
    const float tw = width;
    const float title_y = pos.y - lift + art_size + m.space_3;
    const float text_w = std::max(8.0f, tw - (circular ? 6.0f * ls : 0.0f));
    const std::string title_draw = ui_ellipsize(g_ui_fonts.medium, title_base, title, text_w);
    const std::string meta_draw = ui_ellipsize(g_ui_fonts.body, meta_base, meta, text_w);
    dl->PushClipRect(ImVec2(tx, title_y - 1.0f),
                     ImVec2(tx + tw, title_y + caption_h + 2.0f), true);
    if (circular)
    {
        const float title_fs = title_base * m.text_scale;
        const ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f,
                                                            title_draw.c_str());
        dl->AddText(g_ui_fonts.medium, title_fs,
                    ImVec2(tx + (tw - ts.x) * 0.5f, title_y),
                    ui_with_alpha(ui_text_u32(), card_alpha), title_draw.c_str());
        if (!meta.empty())
        {
            const float meta_fs = meta_base * m.text_scale;
            const ImVec2 ms = g_ui_fonts.body->CalcTextSizeA(meta_fs, FLT_MAX, 0.0f,
                                                             meta_draw.c_str());
            dl->AddText(g_ui_fonts.body, meta_fs,
                        ImVec2(tx + (tw - ms.x) * 0.5f, title_y + title_h + m.space_1),
                        ui_with_alpha(ui_text_dim_u32(), card_alpha), meta_draw.c_str());
        }
    }
    else
    {
        dl->AddText(g_ui_fonts.medium, title_base * m.text_scale, ImVec2(tx, title_y),
                    ui_with_alpha(ui_text_u32(), card_alpha), title_draw.c_str());
        if (!meta.empty())
            dl->AddText(g_ui_fonts.body, meta_base * m.text_scale,
                        ImVec2(tx, title_y + title_h + m.space_1),
                        ui_with_alpha(ui_text_dim_u32(), card_alpha), meta_draw.c_str());
    }
    dl->PopClipRect();
    return r;
}

bool artist_save_pill(const char *id, const char *label, UiIcon icon, ImVec2 pos,
                      ImVec2 size, bool saved)
{
    const UiMetrics &m = ui_m();
    const float ls = m.layout_scale;
    const float text_w = g_ui_fonts.medium
                             ->CalcTextSizeA(16.0f * m.text_scale, FLT_MAX, 0.0f, label)
                             .x;
    if (size.y <= 0.0f)
        size.y = m.control_h;
    if (size.x <= 0.0f)
        size.x = 15.0f * ls + 8.0f * ls + text_w + size.y * 0.9f;
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushID(id);
    const ImGuiID uid = ImGui::GetID("##artist_save_pill");
    ImGui::InvisibleButton("##artist_save_pill", size);
    const ui_kbd::ItemResult kb = ui_kbd::item(size.y * 0.5f);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;
    ImGui::PopID();

    const float hv = ui_pill_hover_value(uid, hovered);
    const float pulse = ui_pill_pulse_value(uid, ImGui::GetTime(), clicked);
    const float press = (pulse >= 0.0f && pulse < 0.4f)
                            ? std::sin(std::clamp(pulse / 0.4f, 0.0f, 1.0f) * 3.14159265f) * 0.02f
                            : 0.0f;
    const float scale = 1.0f + 0.015f * hv - press;
    const ImVec2 centre(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);
    auto P = [&](ImVec2 p) {
        return ImVec2(centre.x + (p.x - centre.x) * scale,
                      centre.y + (p.y - centre.y) * scale);
    };
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float rounding = size.y * 0.5f;
    if (pulse >= 0.0f && pulse < 1.0f)
    {
        const float pr = ui_anim_ease_out(pulse);
        const float grow = size.y * 0.22f * pr;
        dl->AddRect(P(ImVec2(pos.x - grow, pos.y - grow)),
                    P(ImVec2(pos.x + size.x + grow, pos.y + size.y + grow)),
                    ui_accent_u32(0.45f * (1.0f - pr)), rounding + grow, 0, 1.5f);
    }
    if (saved)
    {
        dl->AddRectFilled(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                          ui_accent_u32(0.14f + 0.055f * hv), rounding);
        dl->AddRect(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                    ui_accent_u32(0.40f + 0.18f * hv), rounding, 0, 1.0f);
    }
    else
    {
        dl->AddRectFilled(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                          ImGui::GetColorU32(ImVec4(1, 1, 1, 0.035f + 0.045f * hv)), rounding);
        dl->AddRect(P(pos), P(ImVec2(pos.x + size.x, pos.y + size.y)),
                    ui_with_alpha(ui_border_u32(), 0.7f + 0.3f * hv), rounding, 0, 1.0f);
    }
    ImFont *font = g_ui_fonts.medium;
    const float fs = 16.0f * m.text_scale;
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
    const float icon_size = 15.0f * ls;
    const float gap = 8.0f * ls;
    const float group_w = icon_size + (ts.x > 0.0f ? gap + ts.x : 0.0f);
    const float gx = pos.x + (size.x - group_w) * 0.5f;
    const float gy = pos.y + (size.y - ts.y) * 0.5f;
    const ImU32 text_col = saved
                               ? ui_accent_text_u32()
                               : ui_with_alpha(hv > 0.5f ? ui_text_u32() : ui_text_dim_u32(), 1.0f);
    const ImU32 icon_col = saved
                               ? ui_accent_text_u32()
                               : ui_with_alpha(hv > 0.5f ? ui_accent_text_u32() : ui_text_muted_u32(), 1.0f);
    ui_draw_icon(dl, icon, ImVec2(gx + icon_size * 0.5f, centre.y), icon_size, icon_col, 1.7f);
    if (ts.x > 0.0f)
        dl->AddText(font, fs, ImVec2(gx + icon_size + gap, gy), text_col, label);
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return clicked;
}
} // namespace

void draw_artist_panel(AppState &state)
{
    // Fetches publish under this lock; hold it for the whole frame so a
    // completion can never swap artist_songs/artist_albums mid-draw.
    std::lock_guard<std::recursive_mutex> state_lock(state.artist_mutex);
    const UiMetrics &m = ui_m();
    refresh_saved_artist_metadata(state);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("ArtistBody", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    smooth_scroll_child();
    ui_scroll_top_begin();

    // ---- Hero header (inside the scroll container) ----
    const float avail_w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float art = std::min(170.0f * m.layout_scale, avail_w * 0.34f);
    const ImVec2 hero_pos = ImGui::GetCursorScreenPos();
    TextureInfo ti = state.artist_thumbnail_url.empty() ? TextureInfo{}
                                                        : texture_info(state.artist_thumbnail_url);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 center(hero_pos.x + art * 0.5f, hero_pos.y + art * 0.5f);
    if (ti.id)
    {
        float u0, v0, u1, v1;
        cover_uv(ti, art, art, u0, v0, u1, v1);
        dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, hero_pos,
                            ImVec2(hero_pos.x + art, hero_pos.y + art),
                            ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32_WHITE, art * 0.5f);
    }
    else
    {
        dl->AddCircleFilled(center, art * 0.5f, ImGui::GetColorU32(ui_c().surface_hover), 64);
        ui_draw_icon(dl, UiIcon::Artist, center, art * 0.24f, ui_text_muted_u32(), 1.4f);
    }
    // Soft 1px edge around the portrait.
    dl->AddCircle(center, art * 0.5f - 0.5f * m.layout_scale,
                  ui_overlay_u32(0.16f), 64, 1.0f);

    const float text_x = hero_pos.x + art + m.space_5;
    const float text_w = std::max(80.0f, hero_pos.x + avail_w - text_x);
    float y = hero_pos.y + m.space_1;
    ui_push_micro();
    ImGui::SetCursorScreenPos(ImVec2(text_x, y));
    ImGui::TextColored(ui_c().accent_text, "ARTIST");
    ImGui::PopFont();
    y += 22.0f * m.text_scale;

    std::string title = state.artist_name.empty()
                            ? (state.artist_loading ? "Loading artist..." : "Unknown Artist")
                            : state.artist_name;
    const float title_base = 38.0f;
    const float title_fs = title_base * m.text_scale;
    title = ui_ellipsize(g_ui_fonts.semibold, title_base, title, text_w);
    dl->AddText(g_ui_fonts.semibold, title_fs, ImVec2(text_x, y), ui_text_u32(), title.c_str());
    y += title_fs * 1.22f + m.space_1;

    std::string meta;
    auto add_meta = [&](const std::string &part) {
        if (part.empty())
            return;
        if (!meta.empty())
            meta += "  \xC2\xB7  ";
        meta += part;
    };
    add_meta(artist_stat_text(state.artist_subscribers, "subscribers"));
    add_meta(artist_stat_text(state.artist_monthly_listeners, "monthly listeners"));
    if (!state.artist_songs.empty())
        add_meta(std::to_string(state.artist_songs.size()) + " popular songs");
    else if (state.artist_loading)
        add_meta("Loading...");
    meta = ui_ellipsize(g_ui_fonts.body, 16.0f, meta, text_w);
    dl->AddText(g_ui_fonts.body, 16.0f * m.text_scale, ImVec2(text_x, y),
                ui_text_muted_u32(), meta.c_str());
    y += 16.0f * m.text_scale * 1.25f + m.space_3;

    const float bh = m.button_h;
    const float row_y = y;
    bool play_clicked = ui_pill_button("artist_play", "Play all", UiIcon::Play,
                                       ImVec2(text_x, row_y), ImVec2(0.0f, bh), true, 1.0f,
                                       !state.artist_songs.empty());
    float bx = ImGui::GetItemRectMax().x + m.space_2;
    bool shuffle_clicked = ui_pill_button("artist_shuffle", "Shuffle", UiIcon::Shuffle,
                                          ImVec2(bx, row_y), ImVec2(0.0f, bh), false, 1.0f,
                                          state.artist_songs.size() > 1);
    bx = ImGui::GetItemRectMax().x + m.space_2;
    bool save_clicked = false;
    const bool has_artist = !state.artist_browse_id.empty();
    const bool saved_artist = has_artist && is_artist_saved(state, state.artist_browse_id);
    if (has_artist)
    {
        save_clicked = artist_save_pill("artist_save",
                                        saved_artist ? "Saved" : "Save artist",
                                        saved_artist ? UiIcon::Check : UiIcon::Bookmark,
                                        ImVec2(bx, row_y), ImVec2(0.0f, bh), saved_artist);
    }

    if (play_clicked && !state.artist_songs.empty())
        play_artist_track(state, 0);
    if (shuffle_clicked && state.artist_songs.size() > 1)
    {
        state.settings.shuffle_enabled = true;
        save_settings(state.settings);
        play_artist_track(state, 0);
    }
    if (save_clicked)
    {
        if (saved_artist)
            remove_saved_artist(state, state.artist_browse_id);
        else
            save_current_artist(state);
    }

    const float hero_bottom = std::max(hero_pos.y + art, row_y + bh) + m.space_5;
    ImGui::SetCursorScreenPos(ImVec2(hero_pos.x, hero_bottom));

    // ---- Popular songs ----
    ui_section_header("Popular songs", nullptr);
    if (state.artist_songs.empty())
    {
        if (state.artist_loading)
            ui_empty_state(UiIcon::Artist, "Loading songs", "Fetching this artist");
        else if (state.artist_failed)
        {
            if (ui_error_state(state.artist_error_msg.empty()
                                   ? "Couldn't load this artist."
                                   : state.artist_error_msg.c_str()))
            {
                // Re-run the same background fetch open_artist_view uses.
                state.artist_failed = false;
                state.artist_loading = true;
                state.repaint_requested = true;
                tasks::spawn([&state, id = state.artist_browse_id]() {
                    fetch_artist_into(state, id);
                });
            }
        }
        else
            ui_empty_state(UiIcon::Artist, "No playable songs", "This artist has no tracks available");
    }
    else
    {
        const std::string reveal_key = std::string("artist:") + state.artist_browse_id;
        const ArtistSongReveal reveal = artist_song_reveal(reveal_key, state.artist_songs);
        const float row_pitch = ui_track_row_pitch(ui_elem("list_thumb", 44.0f));
        const float list_start_y = ImGui::GetCursorPosY();
        auto kbd_list = ui_kbd::list_begin("artist_songs", (int)state.artist_songs.size(),
                                           row_pitch, 1);
        ImGuiListClipper clipper;
        clipper.Begin((int)state.artist_songs.size(), row_pitch);
        ui_kbd::list_include(clipper);
        while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
            {
                TrackRowOptions opt;
                opt.show_rank = true;
                opt.rank = i + 1;
                opt.show_duration = true;
                opt.show_plays = true;
                opt.art_size = ui_elem("list_thumb", 44.0f);
                opt.right_pad = 60.0f * m.layout_scale;
                // Rows that were already on screen keep their finished reveal;
                // only the freshly appended five get a new, staggered start.
                double row_reveal = reveal.start;
                // Stagger from the first visible row; the appended tail keeps
                // its own per-step start (see above), so its index stays 0.
                int row_reveal_index = std::max(0, i - clipper.DisplayStart);
                if (reveal.append_start > 0.0 && i >= reveal.append_from)
                {
                    const int step = i - reveal.append_from;
                    row_reveal = reveal.append_start + (double)ui_anim_delay(0.045f * (float)step);
                    row_reveal_index = 0;
                }
                opt.reveal_start = row_reveal;
                opt.reveal_index = row_reveal_index;
                Track t = state.artist_songs[i];
                if (t.thumbnail_url.empty())
                    t.thumbnail_url = state.artist_thumbnail_url;
                if (!t.album.empty())
                {
                    const std::string album_norm =
                        artist_lower_copy(artist_trim_copy(t.album));
                    const std::string title_norm =
                        artist_lower_copy(artist_trim_copy(t.title));
                    // Singles often repeat the song title as the album name.
                    opt.secondary = album_norm == title_norm ? "Single" : t.album;
                }
                ui_track_row(state, t, i, opt);
            }
        // The clipper only advances the cursor over visible rows; move it to
        // the real end of the list before placing the footer button. The pitch
        // includes the inter-row gap, so subtract it to sit just under the
        // final row instead of leaving an awkward empty band.
        ImGui::SetCursorPosY(list_start_y +
                             (float)state.artist_songs.size() * row_pitch -
                             ImGui::GetStyle().ItemSpacing.y + m.space_2);

        if (state.artist_songs_has_more || state.artist_songs_loading)
        {
            if (state.artist_songs_loading)
            {
                ui_push_small();
                ImGui::TextColored(ui_c().text_muted, "Loading more songs...");
                ImGui::PopFont();
            }
            else if (ui_pill_button("artist_more", "Load 5 more songs", UiIcon::ChevronDown,
                                    ImGui::GetCursorScreenPos(),
                                    ImVec2(0.0f, m.control_h), false, 1.0f, true))
            {
                state.artist_songs_loading = true;
                state.repaint_requested = true;
                tasks::spawn([&state, browse = state.artist_browse_id,
                              songs = state.artist_songs_browse_id,
                              offset = state.artist_songs_offset]() {
                    load_more_artist_songs(state, browse, songs, offset);
                });
            }
        }
    }

    // ---- Albums & Singles ----
    if (!state.artist_albums.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_5));
        ui_section_header("Albums & Singles", nullptr);
        const float gap = m.card_gap;
        const float available = ImGui::GetContentRegionAvail().x;
        int max_cols = std::max(1, (int)((available + gap) / (145.0f * m.layout_scale + gap)));
        max_cols = std::min(max_cols, 6);
        const int cols = artist_balanced_cols((int)state.artist_albums.size(), max_cols);
        const float col_w = (available - gap * (cols - 1)) / cols;
        const float card_art = std::min(col_w, 180.0f * m.layout_scale);
        auto kbd_grid = ui_kbd::list_begin("artist_albums",
                                           (int)state.artist_albums.size(),
                                           card_art + 96.0f * m.layout_scale, cols);

        for (int i = 0; i < (int)state.artist_albums.size(); ++i)
        {
            const SavedAlbum &album = state.artist_albums[i];
            const int col = i % cols;
            if (col == 0 && i > 0)
                ImGui::Dummy(ImVec2(0.0f, m.space_2));
            if (col > 0)
                ImGui::SameLine(0.0f, gap);

            ImGui::PushID(i + 10000);
            std::string am = album.year;
            if (am.empty())
                am = state.artist_name;
            const std::string scope = "artist_album_" + album.browse_id;
            MediaCardResult r = artist_media_card(
                "##artist_album",
                album.title.empty() ? "Unknown Album" : album.title,
                am, album.thumbnail_url, scope, col_w, card_art, false, true, 1.0f, i);
            if (r.clicked && !r.double_clicked)
                open_album_view(state, album.browse_id);
            if (r.right_clicked)
                ImGui::OpenPopup("##artist_album_ctx");
            if (ImGui::BeginPopup("##artist_album_ctx"))
            {
                if (ImGui::MenuItem("Open album"))
                    open_album_view(state, album.browse_id);
                const bool saved = is_album_saved(state, album.browse_id);
                if (ImGui::MenuItem(saved ? "Remove saved album" : "Save album"))
                {
                    if (saved)
                        remove_saved_album(state, album.browse_id);
                    else
                    {
                        SavedAlbum a = album;
                        if (a.artist.empty())
                            a.artist = state.artist_name;
                        save_album(state, a);
                    }
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
    }

    // ---- Fans also like ----
    if (!state.artist_related.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_5));
        ui_section_header("Fans also like", nullptr);
        const float gap = m.card_gap;
        const float available = ImGui::GetContentRegionAvail().x;
        int max_cols = std::max(1, (int)((available + gap) / (145.0f * m.layout_scale + gap)));
        max_cols = std::min(max_cols, 6);
        const int cols = artist_balanced_cols((int)state.artist_related.size(), max_cols);
        const float col_w = (available - gap * (cols - 1)) / cols;
        const float card_art = std::min(col_w, 158.0f * m.layout_scale);
        auto kbd_rel = ui_kbd::list_begin("artist_related",
                                          (int)state.artist_related.size(),
                                          card_art + 96.0f * m.layout_scale, cols);
        for (int i = 0; i < (int)state.artist_related.size(); ++i)
        {
            const SavedArtist &a = state.artist_related[i];
            const int col = i % cols;
            if (col == 0 && i > 0)
                ImGui::Dummy(ImVec2(0.0f, m.space_2));
            if (col > 0)
                ImGui::SameLine(0.0f, gap);
            ImGui::PushID(i + 20000);
            std::string sub = artist_short_audience(a.subscribers);
            if (sub.empty())
                sub = "Artist";
            const std::string scope = "artist_related_" + a.browse_id;
            MediaCardResult r = artist_media_card(
                "##related_artist",
                a.name.empty() ? "Unknown Artist" : a.name,
                sub, a.thumbnail_url, scope, col_w, card_art, true, false, 1.0f, i);
            if (r.clicked && !r.double_clicked)
                open_artist_view(state, a.browse_id, a.name);
            ImGui::PopID();
        }
    }

    // ---- About ----
    if (!state.artist_description.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_5));
        ui_section_header("About", nullptr);
        static std::string s_about_key;
        static bool s_about_open = false;
        if (s_about_key != state.artist_browse_id)
        {
            s_about_key = state.artist_browse_id;
            s_about_open = false;
        }
        const std::string collapsed =
            artist_collapse_whitespace(state.artist_description);
        const float desc_avail = ImGui::GetContentRegionAvail().x;
        const float card_w = std::min(desc_avail, 760.0f * m.layout_scale);
        const float card_pad = 14.0f * m.layout_scale;
        const float body_base = 15.0f;
        const float body_fs = body_base * m.text_scale;
        const float line_h = body_fs * 1.52f;
        const float inner_w = std::max(40.0f, card_w - card_pad * 2.0f);
        const std::vector<std::string> all_lines =
            artist_wrap_lines(g_ui_fonts.body, body_base, collapsed, inner_w);
        const int max_lines = 4;
        const bool can_expand = (int)all_lines.size() > max_lines;
        std::vector<std::string> lines;
        if (s_about_open || !can_expand)
            lines = all_lines;
        else
        {
            lines.assign(all_lines.begin(), all_lines.begin() + max_lines);
            if (!lines.empty())
                lines.back() = artist_ellipsize_word(g_ui_fonts.body, body_base,
                                                     lines.back(), inner_w);
        }
        const float link_fs = 13.5f * m.text_scale;
        const float link_line = g_ui_fonts.medium->CalcTextSizeA(
            link_fs, FLT_MAX, 0.0f, "Show less").y;
        const float toggle_gap = 6.0f * m.layout_scale;
        const float card_h = card_pad * 2.0f + (float)lines.size() * line_h +
                             (can_expand ? toggle_gap + link_line : 0.0f);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 card_max(origin.x + card_w, origin.y + card_h);
        ImGui::Dummy(ImVec2(card_w, card_h));
        dl->AddRectFilled(origin, card_max, ui_overlay_u32(0.032f), m.radius_md);
        dl->AddRect(origin, card_max, ui_overlay_u32(0.055f), m.radius_md, 0, 1.0f);
        const ImU32 body_col = ui_with_alpha(ui_text_u32(), 0.80f);
        float ty = origin.y + card_pad;
        for (const std::string &line : lines)
        {
            dl->AddText(g_ui_fonts.body, body_fs, ImVec2(origin.x + card_pad, ty),
                        body_col, line.c_str());
            ty += line_h;
        }
        if (can_expand)
        {
            const char *toggle_label = s_about_open ? "Show less" : "Read more";
            const float lw = g_ui_fonts.medium->CalcTextSizeA(
                link_fs, FLT_MAX, 0.0f, toggle_label).x;
            const ImVec2 lmin(origin.x + card_pad, ty + toggle_gap);
            const ImVec2 lmax(lmin.x + lw, lmin.y + link_line);
            const float chev = 10.0f * m.layout_scale;
            const ImVec2 cmin(lmax.x + 5.0f * m.layout_scale,
                              lmin.y + (link_line - chev) * 0.5f);
            const ImVec2 cmax(cmin.x + chev, cmin.y + chev);
            const ImVec2 clip_min = dl->GetClipRectMin();
            const ImVec2 clip_max = dl->GetClipRectMax();
            const bool visible = lmax.y >= clip_min.y && lmin.y <= clip_max.y &&
                                 lmax.x >= clip_min.x && lmin.x <= clip_max.x;
            const bool hovered = visible && ImGui::IsWindowHovered() &&
                                 (ImGui::IsMouseHoveringRect(lmin, lmax) ||
                                  ImGui::IsMouseHoveringRect(cmin, cmax));
            if (hovered)
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                dl->AddLine(ImVec2(lmin.x, lmax.y - 0.5f),
                            ImVec2(lmax.x, lmax.y - 0.5f),
                            ui_accent_text_u32(), std::max(1.0f, ui_px(1.1f)));
            }
            const ImU32 link_col = hovered ? ui_accent_text_u32()
                                           : ui_with_alpha(ui_accent_text_u32(), 0.86f);
            dl->AddText(g_ui_fonts.medium, link_fs, lmin, link_col, toggle_label);
            ui_draw_icon(dl, s_about_open ? UiIcon::ChevronUp : UiIcon::ChevronDown,
                         ImVec2(cmin.x + chev * 0.5f, cmin.y + chev * 0.5f),
                         chev, link_col, 1.6f);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                s_about_open = !s_about_open;
                state.repaint_requested = true;
            }
        }
        ui_draw_text_links(state.artist_description);
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_5));
    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();
}
