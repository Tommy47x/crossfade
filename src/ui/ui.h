#pragma once

#include "types.h"
#include "app_state.h"

// layout factor. See apply_ui_scale() in main.cpp.
extern float g_ui_layout_scale; // effective layout factor (master * layout)
inline float ui_px(float v) { return v * g_ui_layout_scale; }

// Resolved per-element multipliers (settings.ui_elements, clamped), refreshed
// by apply_ui_scale(). ui_elem() scales `base` by the layout factor AND the
// element's own multiplier, so individual elements can be tuned on their own.
extern std::unordered_map<std::string, float> g_ui_elem;
inline float ui_elem(const char *name, float base)
{
    float m = 1.0f;
    auto it = g_ui_elem.find(name);
    if (it != g_ui_elem.end())
        m = it->second;
    return base * g_ui_layout_scale * m;
}

// Resolved multiplier for a single UI element (1.0 when unset). Text sizes use
// this and then apply the global text scale themselves, so a per-element font
// setting composes with the "Text size" slider instead of replacing it.
inline float ui_elem_mult(const char *name)
{
    auto it = g_ui_elem.find(name);
    return it == g_ui_elem.end() ? 1.0f : it->second;
}


struct ScopedNoMinSize
{
    ScopedNoMinSize() { ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f)); }
    ~ScopedNoMinSize() { ImGui::PopStyleVar(); }
};

// ----------------------------------------------------------------------
// Helper functions (declared for use across UI files)
// ----------------------------------------------------------------------

// Liked songs
std::string liked_file_path();
void save_liked_tracks(const std::vector<Track> &tracks);
std::vector<Track> load_liked_tracks();

// Saved albums
std::string saved_albums_file_path();
void save_saved_albums(const std::vector<SavedAlbum> &albums);
std::vector<SavedAlbum> load_saved_albums();
bool is_album_saved(const AppState &state, const std::string &browse_id);
// Adds the album, or refreshes its metadata if the browse id is already saved.
void save_album(AppState &state, const SavedAlbum &album);
void remove_saved_album(AppState &state, const std::string &browse_id);

// Saved artists
std::string saved_artists_file_path();
void save_saved_artists(const std::vector<SavedArtist> &artists);
std::vector<SavedArtist> load_saved_artists();
bool is_artist_saved(const AppState &state, const std::string &browse_id);
void save_artist(AppState &state, const SavedArtist &artist);
void remove_saved_artist(AppState &state, const std::string &browse_id);

// Album data cache (~/.config/p100/album_cache/<browse_id>.json). Stores the
// full album header + ordered track list so reopening an album is instant and
// works offline. save_album_cache() is safe to call from worker threads.
std::string album_cache_dir();
std::string album_cache_path(const std::string &browse_id);
bool load_album_cache(const std::string &browse_id, Album &out);
void save_album_cache(const Album &album);
// Fetch an album in the background and write it to the cache (no-op when the
// cache already exists). Used after saving an album.
void prefetch_album_cache(const std::string &browse_id);

// Artist data cache (~/.config/p100/artist_cache/<channel_id>.json).
std::string artist_cache_dir();
std::string artist_cache_path(const std::string &browse_id);
bool load_artist_cache(const std::string &browse_id, ArtistInfo &out);
void save_artist_cache(const ArtistInfo &artist);
void prefetch_artist_cache(const std::string &browse_id);

// Podcast show data cache (~/.config/p100/podcast_cache/<browse_id>.json).
// Stores the show header and its episode list so reopening a podcast is
// instant and works offline. save_podcast_cache() is safe to call from
// worker threads.
std::string podcast_cache_dir();
std::string podcast_cache_path(const std::string &browse_id);
bool load_podcast_cache(const std::string &browse_id, PodcastDetails &out);
void save_podcast_cache(const PodcastDetails &details);

// Playback history
std::string history_file_path();
void save_playback_history(const std::vector<Track> &tracks);
std::vector<Track> load_playback_history();

// Play counts (times each song has been played)
std::string play_counts_file_path();
std::unordered_map<std::string, int> load_play_counts();
void save_play_counts(const std::unordered_map<std::string, int> &counts);
int play_count_for(const AppState &state, const std::string &id);

// Play event log + listening stats
std::string play_log_file_path();
std::vector<PlayEvent> load_play_log();
void save_play_log(const std::vector<PlayEvent> &events);
void rebuild_stats(AppState &state);
void draw_stats_panel(AppState &state);
void draw_queue_panel(AppState &state, MpvPlayer &player, bool compact = false);
void draw_party_panel(AppState &state);
// Room correction: measurement flow, curve review and applying the filters.
void draw_room_eq_panel(AppState &state);
void draw_podcasts_panel(AppState &state);
void close_podcast_show(AppState &state);
void load_podcast_library(AppState &state);
// Fullscreen QR takeover (Esc or the close button returns to the app).
void draw_party_fullscreen(AppState &state);
// Small bottom-bar chip shown only while a party is running.
void draw_party_chip(AppState &state);
// Semi-transparent debug window: backend channels + live command log.
void draw_backend_debug(AppState &state);
// Native (C++) backend: session, timings and per-resolve traces.
void draw_native_backend_panel(AppState &state);
// Floating F5 window wrapping the same page.
void draw_native_backend_window(AppState &state);
// F3 AutoMix Inspector developer overlay (default OFF).
void draw_automix_inspector(AppState &state);
// F4 Auto-Sync Inspector developer overlay (default OFF).
void draw_autosync_inspector(AppState &state);

// Radio station page (~/.config/p100/radio_last.cache holds the last station
// so the tab opens with content and warm stream URLs).
void draw_radio_panel(AppState &state);
void ui_radio_init(AppState &state);
void start_radio_from_track(AppState &state, const Track &seed);

// Up-next queue persistence (~/.config/p100/queue.json).
std::string queue_file_path();
void save_play_queue(const std::vector<Track> &tracks);
std::vector<Track> load_play_queue();
// Queue inserts are idempotent: a song already in the queue is not added a
// second time. Returns true when the track was actually inserted.
bool queue_add_next(AppState &state, const Track &track);
bool queue_add_end(AppState &state, const Track &track);
void queue_remove_at(AppState &state, int index);

// Re-applies the ban list to every loaded list/queue and to the current track.
void bans_apply_to_state(AppState &state);

// Line-synced lyrics often put a whole sentence on one row. Split a long line
// into two balanced display rows at the comma/semicolon nearest the middle (or
// the nearest space when there is no sensible punctuation). Returns one entry
// when no split is useful. Used by both the docked panel and immersive view.
std::vector<std::string> split_lyric_display(const std::string &text);

// Pulls the account's YouTube playlists into the unified Playlists panel and
// sidebar (cached first, then one refresh). Safe to call every frame.
void ensure_youtube_playlists(AppState &state);

// Context menu for a YouTube playlist row (Play all / Download all / Export /
// Refresh). `popup_id` must be unique per call site.
void ui_youtube_playlist_context_menu(AppState &state, const std::string &id,
                                      const char *popup_id);
void queue_move(AppState &state, int from, int to);
void queue_clear(AppState &state);

// Recent searches (~/.config/p100/search_recent.txt), newest first.
std::string search_recent_file_path();
void save_search_recent(const std::vector<std::string> &queries);
std::vector<std::string> load_search_recent();

// Playlists
std::string playlists_dir();
void ensure_playlists_dir();
std::string sanitize_filename(const std::string &name);
std::string playlist_path(const std::string &name);
void save_playlist(const std::string &name, const std::vector<Track> &tracks);
std::vector<Track> load_playlist_tracks(const std::string &name);
std::vector<std::string> get_playlist_names();
void delete_playlist(const std::string &name);
void rename_playlist(const std::string &old_name, const std::string &new_name);
std::string playlist_m3u(const Playlist &playlist);
std::string playlist_xspf(const Playlist &playlist);
// Open the MP3 export dialog for a local or YouTube playlist.
void open_playlist_mp3_export(AppState &state, const std::string &name,
                              const std::vector<Track> &tracks);

// Lyrics cache (~/.config/p100/lyrics/<video_id>.json). One file per track;
// loading never touches the network. A definitive "no lyrics" result is
// cached too (as a "none" marker) so it isn't re-fetched every play.
std::string lyrics_dir();
std::string lyrics_cache_path(const std::string &video_id);
bool load_lyrics_cache(const std::string &video_id, Lyrics &out);
void save_lyrics_cache(const std::string &video_id, const Lyrics &lyrics);

// Song About cache (~/.config/p100/about_cache/<video_id>.json). Stores the
// fast metadata plus the yt-dlp extras (likes, upload date and comments) so
// reopening an About card is instant and works offline. save_about_cache() is
// safe to call from worker threads.
std::string about_cache_dir();
std::string about_cache_path(const std::string &video_id);
bool load_about_cache(const std::string &video_id, SongAboutData &out);
void save_about_cache(const std::string &video_id, const SongAboutData &data);

// YouTube chapter cache (~/.config/crossfade/chapter_cache/<id>.json).
std::string chapter_cache_dir();
std::string chapter_cache_path(const std::string &video_id);
bool load_chapter_cache(const std::string &video_id, std::vector<ChapterMarker> &out);
void save_chapter_cache(const std::string &video_id,
                        const std::vector<ChapterMarker> &chapters);

// Shared UI helpers
// Switch tabs through the same path the sidebar uses (loads playlist/library
// data, invalidates forward navigation). Used by keyboard navigation.
void ui_activate_tab(AppState &state, Tab tab);
// Return to the previous logical view (album/artist/queue, or Home from
// Settings). Used by the header back button and the Escape shortcut.
void ui_go_back(AppState &state);
// Return to the view ui_go_back() last left. No-op when there is nothing
// to return to.
void ui_go_forward(AppState &state);
bool ui_can_go_back(const AppState &state);
bool ui_can_go_forward(const AppState &state);
void ui_history_init(AppState &state);
void ui_history_navigate_current(AppState &state);
void ui_history_sync_active(AppState &state);
void ui_nav_scroll_capture(bool active);
bool ui_nav_scroll_restored_this_frame();
void ui_load_podcast_show(AppState &state, const PodcastShow &show);
// Drop any pending forward target. Call when the user navigates somewhere
// new so stale forward targets can't fire later.
void ui_invalidate_forward(AppState &state);
int ui_tracks_duration(const std::vector<Track> &tracks);
std::string ui_format_duration(int seconds);
void ui_reset_search(AppState &state);
void ui_set_search(AppState &state, const std::string &query);
// Search field drawn inside the Home panel body. Shares the top bar's buffer
// and debounce, so the feed never looks dead when it is empty (guest mode,
// a failed refresh) -- typing here starts a normal search. `width` is the
// field width in pixels; pass 0 for a sensible default.
void ui_home_search_field(AppState &state, float width = 0.0f);
bool ui_open_external_url(const std::string &url);
void ui_copy_to_clipboard(const std::string &text);
// Floating search typeahead dropdown. Submitted after every other window so
// it renders on top without a popup (which would steal the search field's
// keyboard focus).
void draw_search_suggestions_overlay(AppState &state);
bool is_track_liked(const AppState &state, const std::string &id);
void toggle_like(AppState &state, const Track &track);

void load_downloaded_tracks(AppState &state);
// Background repair for downloaded-track metadata. Older sidecars were written
// from a truncated yt-dlp JSON capture, so they carry a title but no artist or
// thumbnail. Local play-log/liked/history/queue/playlist entries are used
// first; when `fetch_missing` is set, the rest are looked up through the
// backend. Missing thumbnails are derived from the video id immediately.
// Publishes `state.repaired_meta` for the main loop to apply to the play log.
void start_download_metadata_repair(AppState &state, bool fetch_missing);
bool download_metadata_repair_running();
void download_metadata_repair_progress(int &done, int &total, int &updated);
// Load the local-song index once. Stats/Studio need the on-disk paths
// for "local:" ids that appear in the play log.
void ensure_local_tracks_loaded(AppState &state);
std::string local_track_url(const AppState &state, const std::string &id);
// Fill missing album/artist ids for the current track by finding it in the
// loaded lists. Needed for sessions saved before those ids were persisted.
void resolve_current_track_links(AppState &state);
// Delete one downloaded song from disk (audio file, its .meta.json sidecar
// and any cached lyrics) and drop it from the in-memory download lists.
// Takes the id by value: callers may pass a reference into the very vector
// being erased, which would dangle the moment it shrinks.
void delete_downloaded_track(AppState &state, std::string id);

// Playlist source helpers. Returns an immutable snapshot you can hold
// across frames; the underlying vector is replaced (never mutated) by
// worker threads via atomic swap.
using TrackListPtr = std::shared_ptr<const std::vector<Track>>;
// Non-owning alias around a main-thread vector (liked/playlists/history/
// local search) so playlist access is uniform everywhere.
TrackListPtr alias_of(const std::vector<Track> &v);
TrackListPtr get_playlist(const AppState &state);
// Pure Tab -> list source mapping (side-effect-free; callers still do their
// own loading/refresh work).
PlaylistSource playlist_source_for_tab(Tab tab);

// Settings
void save_settings(const Settings &settings);
Settings load_settings();
void draw_settings_panel(AppState &state);
// Poll the detached sign-in helper's result/log. Main thread, every frame;
// completes even when the Settings panel is not open.
void ui_auth_poll(AppState &state);

// Session persistence
void save_session(const AppState &state, const class MpvPlayer &player,
                  int volume_override = -1);
void load_session(AppState &state);

// Album navigation
void open_album_view(AppState &state, const std::string &browse_id);
void open_album_from_track(AppState &state, const Track &track);
void close_album_view(AppState &state);

// Artist navigation
// Ids are taken by value: callers often pass a field from state.artist_related
// and this function clears that vector, which used to leave the reference
// dangling and send a garbage id to the backend.
void open_artist_view(AppState &state, std::string browse_id,
                      std::string display_name = "", bool record_back = true);
void open_artist_from_track(AppState &state, const Track &track);
void close_artist_view(AppState &state);
// Split "A, B, C" credits into individual names (trimmed, deduplicated).
std::vector<std::string> split_artist_names(const std::string &artist);
// URLs found in a description, rendered as clickable links.
std::vector<std::string> extract_urls(const std::string &text);
void ui_draw_text_links(const std::string &text);
// Open one credit. `fallback_id` is used for the primary artist (the track's
// artist_id); other names are resolved with a background artist search.
void open_artist_by_name(AppState &state, const std::string &name,
                         const std::string &fallback_id = std::string());
// Consumes a resolved name lookup (called once a frame from the main content
// window, like the playlist context tick).
void ui_artist_open_tick(AppState &state);
// Popup listing the credits of a multi-artist row. The caller opens `popup_id`
// (e.g. on the truncated link) and calls this to render the choice.
void ui_artist_picker_popup(AppState &state, const char *popup_id,
                            const std::vector<std::string> &names,
                            const std::string &first_artist_id);

// ----------------------------------------------------------------------
// Smooth scrolling
// The event loop integrates wheel/touch input into a pixel delta for the
// current frame. Smooth-scrolled children opt out of ImGui's native wheel
// handling (NoScrollWithMouse) and apply this delta themselves.
// ----------------------------------------------------------------------
void add_scroll_pixels(float delta_pixels);
void scroll_clamp_feedback(float unapplied);
float take_scroll_clamp_feedback();
void smooth_scroll_begin_frame();
void smooth_scroll_child();
// Same, but reports whether this child consumed this frame's wheel/touch
// pixels and returns the scroll target it just scheduled.
bool smooth_scroll_child_ex(float *applied_target = nullptr);
// Cancels any in-flight wheel/touch fling (defined in the input layer).
void reset_wheel_scroll();
// Jump the current scroll child back to the top immediately. Drops the
// sub-pixel continuity base and any in-flight fling or back-to-top animation,
// so an external content change (new search results) neither glides from a
// stale offset nor gets pulled back by inertia.
void ui_scroll_to_top();
// Ask the next scroll child that supports back-to-top to jump to the start.
// The keyboard shortcut sets this; ui_scroll_top_begin() consumes it.
void ui_request_scroll_top();

// Direct-manipulation touch zones (bottom-bar sliders). A finger that lands
// inside one is translated into a mouse drag by the input layer instead of a
// scroll gesture, so the slider tracks the finger. Coordinates are screen
// space; the zones are republished every frame and cleared when not shown.
// `ui_set_touch_drag_zone` replaces the whole list (enabled=false clears it),
// `ui_add_touch_drag_zone` appends (seek strip, seek slider, volume slider).
void ui_set_touch_drag_zone(bool enabled, float x0, float y0, float x1, float y1);
void ui_add_touch_drag_zone(float x0, float y0, float x1, float y1);
bool ui_touch_drag_zone_contains(float x, float y);

// Lyrics panel animation signal. The panel sets this while its auto-centre
// scroll / fade-in is running; the main loop consumes it (like
// UI motion) to keep rendering at 60 FPS until the motion settles.
void set_lyrics_animating(bool active);
bool is_lyrics_animating();

// ----------------------------------------------------------------------
// Motion helpers. Dear ImGui is immediate-mode, so every animation is
// driven by timestamps/state stored on our side. These helpers centralise
// the intensity setting, easing, list reveal clocks and texture fades.
// ----------------------------------------------------------------------
extern int g_ui_animation_level; // 0 off, 1 subtle, 2 standard, 3 playful
inline bool ui_animations_enabled() { return g_ui_animation_level > 0; }
float ui_anim_ease_out(float t);
float ui_anim_duration(float base_seconds);
float ui_anim_delay(float base_seconds);
float ui_anim_offset(float base_px);
float ui_anim_approach(float current, float target, float speed);
float ui_anim_clamp01f(float v);
float ui_anim_ease_out_back(float t);
void ui_anim_request();

// Shared entrance clock used by the page panels: one start stamp drives the
// hero pop, staggered rows/chips and section fades, and in_view() keeps
// content below the fold from animating until it scrolls in.
struct UiPageAnim
{
    double now = 0.0;
    double start = 0.0;

    float stagger(float delay, float dur) const
    {
        if (!ui_animations_enabled())
            return 1.0f;
        const float d = ui_anim_delay(delay);
        const float du = ui_anim_duration(dur);
        if (du <= 0.0001f)
            return 1.0f;
        return ui_anim_ease_out(ui_anim_clamp01f((float)((now - start - d) / du)));
    }

    float pop(float delay, float dur) const
    {
        if (!ui_animations_enabled())
            return 1.0f;
        const float d = ui_anim_delay(delay);
        const float du = ui_anim_duration(dur);
        if (du <= 0.0001f)
            return 1.0f;
        return ui_anim_ease_out_back(ui_anim_clamp01f((float)((now - start - d) / du)));
    }

    float in_view(float screen_y, float span = 120.0f) const
    {
        if (!ui_animations_enabled())
            return 1.0f;
        const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
        return ui_anim_ease_out(ui_anim_clamp01f((bottom - screen_y) / ui_px(span)));
    }
};
bool is_ui_animating();
// Staggered entrance for custom-drawn library rows (playlists, chips-like
// lists). The caller draws with ImDrawList, so alpha/dx are returned and
// applied to the colours and position. `start` is the list reveal timestamp
// (ui_anim_list_reveal); rows snap in from the left and overshoot a hair.
struct UiEntrance
{
    float alpha = 1.0f;
    float dx = 0.0f;
    bool animating = false;
};
UiEntrance ui_entrance(double start, int index, float delay_step = 0.03f,
                       float base_delay = 0.05f, float slide_x = 32.0f);
// Page-epoch: bumped on tab switch / search reset. Panels compare their
// stored epoch against this to decide whether to replay their entrance.
uint64_t ui_page_epoch();
void ui_bump_page_epoch();
// Normalized sidebar morph (0 = collapsed rail, 1 = expanded). Frame-rate
// independent, interruptible and stable across repeated calls in one frame.
float ui_anim_sidebar_t(float target);
// Freezes the sidebar morph clock while a fullscreen takeover is up so the
// shell resumes exactly where it was when fullscreen exits.
void ui_anim_sidebar_freeze(bool frozen);
// Timestamp-driven width animation for the lyrics drawer. Callers may invoke
// this several times per frame; the returned value is stable until the next
// frame.
float ui_anim_lyrics_width(float target_width);

// Returns the reveal start timestamp for a track list, resetting it when the
// content identity changes. `token` can be a shared_ptr address; size and the
// first/last ids catch appends and most refreshes as well.
double ui_anim_list_reveal(const char *key, uint64_t token, size_t count,
                           const std::string &first_id,
                           const std::string &last_id);
double ui_anim_track_list_reveal(const char *key, const std::vector<Track> &tracks,
                                 uint64_t token = 0);
// Forces every list reveal clock to restart on the next frame. Used on tab
// switches so returning to a tab replays the stagger instead of showing the
// already-finished state.
void ui_anim_reset_list_reveals();

// Returns a reveal timestamp for a row entering the visible scroll area.
// Unlike the list reveal above this repeats every time the row leaves and
// re-enters the viewport, so scrolling keeps a consistent fade-in.
// When several rows enter in the same frame they form a batch; out_order gets
// that row's position in the batch so the caller can stagger them.
double ui_anim_scroll_reveal(int scope, int index, const std::string &id,
                             int *out_order = nullptr);

// Fades a thumbnail in the first time it becomes available (per URL).
float ui_anim_texture_alpha(const std::string &url);

// Paints the top/bottom fade over the current scroll child so its content
// dissolves into the ambient backdrop. Call just before EndChild() on a
// NoBackground scroll child; no-op when the child cannot scroll. `height` is
// the band height in logical pixels (0 disables the fade). Content stays at
// full opacity: the fade is a backdrop-matched overlay, not per-element alpha.
// Also draws the floating back-to-top button claimed by ui_scroll_top_begin().
void ui_draw_scroll_edge_fades(float height);
// Soft vertical edge dissolve painted with AddRectFilledMultiColor. The
// gradient colour is sampled from the ambient backdrop at the panel edge.
void ui_draw_vertical_fade(ImDrawList *dl, ImVec2 p0, ImVec2 p1, bool top_edge,
                           float strength = 0.72f);

// Claims the floating back-to-top button for the current scroll child. Must be
// called near the start of the child (right after BeginChild), before any rows
// are submitted: the button's hit target is claimed first so the row beneath
// it cannot also react to the click. ui_draw_scroll_edge_fades() paints it.
void ui_scroll_top_begin();

// True while a back-to-top jump is scrolling the current frame. Rows skip
// their scroll-entrance stagger then, so the view slides cleanly instead of
// cascading every row that enters the viewport.
bool ui_scroll_top_animating();

// ----------------------------------------------------------------------
// UI drawing functions
// ----------------------------------------------------------------------
void draw_sidebar(AppState &state);
// Warm stream URLs for the first `count` uncached tracks of a list (main.cpp).
// Serialized on the dedicated prefetch backend channel (never the main or play
// channel); pass `cancel_search_id` to abort remaining entries when search_id
// moves on.
void prefetch_urls_for(const std::vector<Track> &tracks, size_t count,
                       int cancel_search_id = 0, size_t batch = 0);
// Serial variant: one backend request at a time, cancelled when `cancel_token`
// no longer equals `token`. Used by Radio so speculative warming never puts a
// long queue in front of the user's next station request.
void prefetch_urls_for_serial(const std::vector<Track> &tracks, size_t count,
                              const std::atomic<uint64_t> *cancel_token,
                              uint64_t token);
void draw_content_header(AppState &state);
void draw_main_ui(AppState &state, MpvPlayer &player);
// Fullscreen video view: a viewport-sized takeover that replaces the normal
// shell (sidebar, top bar, main content and bottom bar) while theater mode is
// active.
void draw_video_fullscreen(AppState &state, MpvPlayer &player);
// True while either fullscreen takeover (video theater or immersive lyrics)
// owns the whole viewport.
inline bool ui_is_fullscreen(const AppState &state)
{
    return (state.video_active && state.video_theater) || state.lyrics_immersive;
}
// Clears the deferred search typeahead and releases search focus state; called
// when entering fullscreen so no hidden dropdown can linger over the takeover.
void ui_close_search_overlay(AppState &state);
void ui_draw_page_heading(const char *title, const char *subtitle = nullptr);
void draw_right_panel_tabs(AppState &state, ImVec2 origin);
float ui_right_panel_tabs_width();
float ui_right_panel_tabs_height();
void draw_playlists_panel(AppState &state);
// Shared playlist right-click menu (Playlists tab and sidebar). The caller
// opens `popup_id` in the row's PushID scope, then calls this to render it.
void ui_playlist_context_menu(AppState &state, int index, const char *popup_id);
// Applies deferred context-menu actions (delete, rename/export tab switch).
// Call once per frame from the main content window.
void ui_playlist_context_tick(AppState &state);
void draw_albums_panel(AppState &state);
void draw_album_panel(AppState &state);
void draw_artists_panel(AppState &state);
void draw_artist_panel(AppState &state);
void draw_youtube_panel(AppState &state);
void draw_studio_panel(AppState &state, MpvPlayer &player);
void draw_bottom_bar(AppState &state, MpvPlayer &player);
void draw_lyrics_panel(AppState &state, MpvPlayer &player, float width, float height);
// Song "About" card: metadata dialog shared by every track context menu.
void ui_song_about_request(const Track &track);
void draw_song_about(AppState &state);
// Inline About content for the docked lyrics panel when a track has no lyrics.
void ui_song_about_inline(AppState &state, const Track &track, float width, float height);
// Full-window, effects-driven lyrics view. Drawn as a top-most modal takeover
// so it also blocks the bottom bar / panels underneath.
void draw_lyrics_immersive(AppState &state, MpvPlayer &player);
// Floating transport/seek dock shared by the lyrics takeover and video theater.
void draw_immersive_playback_dock(AppState &state, MpvPlayer &player, float alpha,
                                  bool motion, const Lyrics *lyrics);
// Enters/exits the full-screen lyrics takeover. When the current track has no
// usable lyrics yet, opens the docked panel so its loading / none state is
// visible. Shared by the bottom-bar button and the Enter shortcut.
void ui_toggle_immersive_lyrics(AppState &state);

// Shared lyrics timing helpers so the docked panel and the immersive view can
// never disagree about which track or line is current.
Track lyrics_display_track(const AppState &state);
bool lyrics_ui_marked_instrumental(const std::string &id);
// Shared per-frame, strictly monotonic visual clock (one raw mpv sample per
// frame, reset only by explicit seek/track/deck-swap/dataset epochs).
double lyrics_visual_time(const AppState &state, const MpvPlayer &player);
double lyrics_playback_time(const AppState &state, const MpvPlayer &player);
int lyrics_active_line(const Lyrics &lyrics, const AppState &state, const MpvPlayer &player);
struct LyricsProgressView
{
    int line = -1;
    int word = -1;
    int syllable = -1;
    float fill = 0.0f;
};
// Ratcheted highlight progress for the lead line (updated once per frame).
LyricsProgressView lyrics_current_progress(const AppState &state,
                                           const MpvPlayer &player,
                                           const Lyrics &lyrics);
// Independent per-[bg:...] span progress latch (same frame clock, own
// monotonic word/syllable/fill ratchet so backing vocals never pull the lead
// line backward or vice versa).
LyricsProgressView lyrics_bg_progress(const AppState &state,
                                      const MpvPlayer &player,
                                      const Lyrics &lyrics, int line_index);
// Monotonic per-renderer identity for the shared lyrics clock: used by the
// progressive highlight smoothing state to reset immediately on track changes
// and seeks/line clicks (seek_epoch bumps).
std::uint64_t lyrics_track_generation();
std::uint64_t lyrics_seek_epoch();
// Soft feathered horizontal alpha wipe for a batch of freshly emitted lit
// glyph vertices [v0, v1). Multiplies existing vertex alpha so caller edge
// fades / backing-vocal opacity remain intact.
void apply_horizontal_alpha_sweep(ImDrawList *draw_list, int v0, int v1,
                                  float sweep_x, float feather_px,
                                  float base_alpha);
// Critically-damped monotonic sweep chase for one rendered lyric row,
// keyed by (track_gen, seek_epoch, line, row, span). Never regresses inside
// the same key; resets automatically on generation/seek epoch changes.
float ui_lyrics_smooth_sweep(std::uint64_t track_gen, std::uint64_t seek_epoch,
                             int line_index, int row_index, int span_id,
                             float target_x, float min_x, float max_x,
                             float lag_floor_x, float dt);
