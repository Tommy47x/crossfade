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

void open_artist_view(AppState &state, const std::string &browse_id,
                      const std::string &display_name)
{
    if (browse_id.empty())
        return;

    std::vector<Track> prefetch_songs;
    {
        std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
        if (state.current_tab == Tab::Artist && state.artist_browse_id == browse_id)
            return;

        ui_invalidate_forward(state);
        state.artist_return_tab = state.current_tab;
        state.artist_return_source = state.current_playlist_source;
        if (state.artist_return_source == PlaylistSource::PLAYLIST)
            state.artist_return_playlist_index = state.selected_playlist_index;
        else
            state.artist_return_playlist_index = -1;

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
        ui_invalidate_forward(state);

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

void draw_artist_panel(AppState &state)
{
    // Fetches publish under this lock; hold it for the whole frame so a
    // completion can never swap artist_songs/artist_albums mid-draw.
    std::lock_guard<std::recursive_mutex> state_lock(state.artist_mutex);
    const UiMetrics &m = ui_m();
    refresh_saved_artist_metadata(state);

    const float art = std::min(170.0f * m.layout_scale, ImGui::GetContentRegionAvail().x * 0.34f);
    const ImVec2 hero_pos = ImGui::GetCursorScreenPos();
    TextureInfo ti = state.artist_thumbnail_url.empty() ? TextureInfo{} : texture_info(state.artist_thumbnail_url);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 center(hero_pos.x + art * 0.5f, hero_pos.y + art * 0.5f);
    if (ti.id)
    {
        float u0, v0, u1, v1;
        cover_uv(ti, art, art, u0, v0, u1, v1);
        dl->AddImageRounded((ImTextureID)(intptr_t)ti.id, hero_pos, ImVec2(hero_pos.x + art, hero_pos.y + art),
                            ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32_WHITE, art * 0.5f);
    }
    else
    {
        dl->AddCircleFilled(center, art * 0.5f, ImGui::GetColorU32(ui_c().surface_hover), 48);
        ui_draw_icon(dl, UiIcon::Artist, center, art * 0.24f, ui_text_muted_u32(), 1.4f);
    }

    const float text_x = hero_pos.x + art + m.space_5;
    const float text_w = std::max(80.0f, hero_pos.x + ImGui::GetContentRegionAvail().x - text_x);
    float y = hero_pos.y + m.space_1;
    ui_push_micro();
    ImGui::SetCursorScreenPos(ImVec2(text_x, y));
    ImGui::TextColored(ui_c().accent_text, "ARTIST");
    ImGui::PopFont();
    y += 22.0f * m.text_scale;

    std::string title = state.artist_name.empty() ? (state.artist_loading ? "Loading artist..." : "Unknown Artist") : state.artist_name;
    title = ui_ellipsize(g_ui_fonts.semibold, 34.0f, title, text_w);
    dl->AddText(g_ui_fonts.semibold, 34.0f * m.text_scale, ImVec2(text_x, y), ui_text_u32(), title.c_str());
    y += 34.0f * m.text_scale * 1.25f + m.space_1;

    std::string meta;
    if (!state.artist_subscribers.empty())
        meta += state.artist_subscribers + " subscribers";
    if (!state.artist_monthly_listeners.empty())
        meta += (meta.empty() ? "" : "  ·  ") + state.artist_monthly_listeners + " monthly listeners";
    if (!state.artist_songs.empty())
        meta += (meta.empty() ? "" : "  ·  ") + std::to_string(state.artist_songs.size()) + " popular songs";
    else if (state.artist_loading)
        meta += (meta.empty() ? "" : "  ·  ") + std::string("Loading...");
    meta = ui_ellipsize(g_ui_fonts.body, 16.0f, meta, text_w);
    dl->AddText(g_ui_fonts.body, 16.0f * m.text_scale, ImVec2(text_x, y), ui_text_muted_u32(), meta.c_str());
    y += 16.0f * m.text_scale * 1.25f + m.space_3;

    ImGui::SetCursorScreenPos(ImVec2(text_x, y));
    const ImVec2 row_pos = ImGui::GetCursorScreenPos();
    const float bh = m.button_h;
    float bx = row_pos.x;
    if (ui_pill_button("artist_play", "Play all", UiIcon::Play, ImVec2(bx, row_pos.y),
                       ImVec2(0.0f, bh), true, 1.0f, !state.artist_songs.empty()))
        play_artist_track(state, 0);
    bx = ImGui::GetItemRectMax().x + m.space_2;
    if (!state.artist_browse_id.empty())
    {
        const bool saved = is_artist_saved(state, state.artist_browse_id);
        if (ui_pill_button("artist_save", saved ? "Saved" : "Save artist",
                           saved ? UiIcon::Check : UiIcon::Artist,
                           ImVec2(bx, row_pos.y), ImVec2(0.0f, bh), false, 1.0f, true))
        {
            if (saved)
                remove_saved_artist(state, state.artist_browse_id);
            else
                save_current_artist(state);
        }
    }

    const float hero_bottom = std::max(hero_pos.y + art, y + m.button_h) + m.space_4;
    ImGui::SetCursorScreenPos(ImVec2(hero_pos.x, hero_bottom));

    ImGui::BeginChild("ArtistBody", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ui_scroll_top_begin();

    if (!state.artist_description.empty())
    {
        ui_section_header("About");
        // Collapse long bios to a readable teaser and offer the full text on
        // demand. Keyed by artist so switching profile resets the expansion.
        static std::string s_about_key;
        static bool s_about_open = false;
        if (s_about_key != state.artist_browse_id)
        {
            s_about_key = state.artist_browse_id;
            s_about_open = false;
        }
        const std::string &full = state.artist_description;
        const size_t kTeaser = 500;
        const bool has_more = full.size() > kTeaser;
        std::string desc = full;
        if (has_more && !s_about_open)
        {
            size_t cut = kTeaser;
            // Do not split a UTF-8 sequence in the middle.
            while (cut > 0 && (static_cast<unsigned char>(full[cut]) & 0xC0) == 0x80)
                --cut;
            desc = full.substr(0, cut) + "...";
        }
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(ui_c().text_muted, "%s", desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        if (has_more)
        {
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
            if (ui_pill_button("artist_about_more", s_about_open ? "Show less" : "Read more",
                               s_about_open ? UiIcon::ChevronUp : UiIcon::ChevronDown,
                               ImGui::GetCursorScreenPos(),
                               ImVec2(0.0f, m.control_h), false, 1.0f, true))
                s_about_open = !s_about_open;
        }
        ui_draw_text_links(full);
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
    }

    // Stickiness: how much this artist keeps coming back, month by month.
    // Wait for the songs so the card animates in after the page is populated.
    if (!state.artist_loading && !state.artist_songs.empty())
    {
        int monthly[12] = {0};
        static std::string s_sticky_key;
        static double s_sticky_start = -1.0;
        if (s_sticky_key != state.artist_browse_id)
        {
            s_sticky_key = state.artist_browse_id;
            s_sticky_start = ImGui::GetTime();
        }
        float sticky = 1.0f;
        if (ui_animations_enabled() && s_sticky_start >= 0.0)
        {
            const float tt = (float)std::min(
                1.0, (ImGui::GetTime() - s_sticky_start) / ui_anim_duration(0.35));
            sticky = 1.0f - std::exp2(-10.0f * tt);
            if (tt < 1.0f)
                ui_anim_request();
        }
        time_t now = time(nullptr);
        struct tm today_tm;
#ifdef _WIN32
        localtime_s(&today_tm, &now);
#else
        localtime_r(&now, &today_tm);
#endif
        const std::string who = state.artist_name;
        for (const PlayEvent &ev : state.play_log)
        {
            if (who.empty() || ev.artist.find(who) == std::string::npos)
                continue;
            time_t t = (time_t)ev.ts;
            struct tm ev_tm;
#ifdef _WIN32
            localtime_s(&ev_tm, &t);
#else
            localtime_r(&t, &ev_tm);
#endif
            const int back = (today_tm.tm_year - ev_tm.tm_year) * 12 +
                             (today_tm.tm_mon - ev_tm.tm_mon);
            if (back >= 0 && back < 12)
                monthly[11 - back]++;
        }
        int peak = 1;
        for (int v : monthly)
            peak = std::max(peak, v);
        ImGui::Dummy(ImVec2(0.0f, (1.0f - sticky) * ui_anim_offset(10.0f)));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float h = 74.0f * m.layout_scale;
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 p1(p.x + w, p.y + h);
        dl->AddRectFilled(p, p1,
                          ui_with_alpha(ui_overlay_u32(state.settings.day_mode ? 0.03f
                                                                               : 0.045f),
                                        sticky),
                          m.radius_md);
        dl->AddRect(p, p1, ui_with_alpha(ui_border_u32(), sticky), m.radius_md);
        ui_push_micro();
        dl->AddText(g_ui_fonts.body, 15.0f * m.text_scale,
                    ImVec2(p.x + m.space_4, p.y + m.space_2),
                    ui_with_alpha(ui_text_muted_u32(), sticky),
                    "STICKINESS · PLAYS PER MONTH");
        ImGui::PopFont();
        const float chart_x = p.x + m.space_4;
        const float chart_r = p.x + w - m.space_4;
        const float bar_gap = 3.0f * m.layout_scale;
        const float bar_w = std::max(2.0f, (chart_r - chart_x - bar_gap * 11.0f) / 12.0f);
        const float base_y = p.y + h - m.space_3;
        const float max_h = h - m.space_3 - 26.0f * m.layout_scale;
        for (int i = 0; i < 12; ++i)
        {
            const float bh = std::max(2.0f, (float)monthly[i] / (float)peak * max_h) *
                             sticky;
            dl->AddRectFilled(ImVec2(chart_x + i * (bar_w + bar_gap), base_y - bh),
                              ImVec2(chart_x + i * (bar_w + bar_gap) + bar_w, base_y),
                              ui_with_alpha(i == 11 ? ui_accent_u32(0.95f)
                                                    : ui_accent_u32(0.40f),
                                            sticky),
                              std::min(3.0f * m.layout_scale, bar_w * 0.5f));
        }
        ImGui::Dummy(ImVec2(w, h));
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
    }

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
            opt.art_size = ui_elem("list_thumb", 44.0f);
            // Rows that were already on screen keep their finished reveal;
            // only the freshly appended five get a new, staggered start.
            double row_reveal = reveal.start;
            // Stagger from the first visible row; the appended tail keeps its
            // own per-step start (see above), so its index stays 0.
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
                opt.secondary = t.album;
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

    if (!state.artist_albums.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
        ui_section_header("Albums & Singles", nullptr);
        const float gap = m.card_gap;
        const float available = ImGui::GetContentRegionAvail().x;
        int cols = std::max(1, (int)((available + gap) / (145.0f * m.layout_scale + gap)));
        cols = std::min(cols, 6);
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
                ImGui::Dummy(ImVec2(0.0f, m.space_1));
            if (col > 0)
                ImGui::SameLine(0.0f, gap);

            ImGui::PushID(i + 10000);
            std::string am = album.year;
            if (am.empty())
                am = state.artist_name;
            MediaCardResult r = ui_media_card("##artist_album", album.title.empty() ? "Unknown Album" : album.title,
                                              am, album.thumbnail_url, col_w, card_art, false, false,
                                              1.0f, i);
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

    if (!state.artist_related.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
        ui_section_header("Fans also like", nullptr);
        const float gap = m.card_gap;
        const float available = ImGui::GetContentRegionAvail().x;
        int cols = std::max(1, (int)((available + gap) / (145.0f * m.layout_scale + gap)));
        cols = std::min(cols, 6);
        const float col_w = (available - gap * (cols - 1)) / cols;
        const float card_art = std::min(col_w, 180.0f * m.layout_scale);
        auto kbd_rel = ui_kbd::list_begin("artist_related",
                                          (int)state.artist_related.size(),
                                          card_art + 96.0f * m.layout_scale, cols);
        for (int i = 0; i < (int)state.artist_related.size(); ++i)
        {
            const SavedArtist &a = state.artist_related[i];
            const int col = i % cols;
            if (col == 0 && i > 0)
                ImGui::Dummy(ImVec2(0.0f, m.space_1));
            if (col > 0)
                ImGui::SameLine(0.0f, gap);
            ImGui::PushID(i + 20000);
            std::string sub = a.subscribers.empty() ? "Artist" : a.subscribers;
            MediaCardResult r = ui_media_card("##related_artist", a.name, sub,
                                              a.thumbnail_url, col_w, card_art, false,
                                              false, 1.0f, i);
            if (r.clicked && !r.double_clicked)
                open_artist_view(state, a.browse_id, a.name);
            ImGui::PopID();
        }
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_4));
    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();
}
