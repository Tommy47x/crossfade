#pragma once

// Shared internals for the app*.cpp translation units. Only what genuinely
// crosses a module boundary lives here; file-local helpers stay static.

#include <SDL2/SDL.h>
#include <imgui.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <string>
#include <vector>

#include "ui.h"
#include "diagnostics.h"
#include "crossfade.h"

#define DLOG(...) do { fputs("[p100] ", stderr); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fflush(stderr); diagnostics::logf("app", __VA_ARGS__); } while (0)
#define DNOW() ((long long)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()))

class MpvPlayer;
class MprisPlayer;

extern AppState g_state;
extern std::unique_ptr<MpvPlayer> g_player;
extern MpvPlayer *g_player_raw;
extern std::unique_ptr<MpvPlayer> g_fade_player;
extern MprisPlayer *g_mpris;
extern std::function<void(const std::string &)> g_main_event_cb;
extern std::function<void(const std::string &)> g_fade_event_cb;
extern std::mutex g_data_mutex;

extern float g_ui_layout_scale;
extern std::unordered_map<std::string, float> g_ui_elem;

struct PlayRequest
{
    std::string path;      // local file or resolved stream URL
    std::string id;        // video id (for the offline cache)
    bool remote;           // true when path is a network stream to be recorded
    std::uint64_t gen = 0; // play generation the request was issued for
    int expected_duration_sec = 0; // from track metadata; guards against wrong streams
};
extern std::queue<PlayRequest> g_play_queue;
extern std::mutex g_play_queue_mutex;
extern std::atomic<std::uint64_t> g_play_generation;

extern std::map<std::string, std::string> g_prefetched_urls;
extern std::mutex g_prefetch_mutex;

extern bool g_endless_waiting;
extern std::string g_endless_seed;
extern bool g_endless_attempted;

extern bool g_force_fresh_resolve;
extern int g_play_retry_count;

extern crossfade::State g_cf;
extern std::chrono::steady_clock::time_point g_loading_since;
extern double g_pending_restore_seek;
extern std::string g_pending_restore_seek_id;
extern std::uint64_t g_pending_restore_seek_gen;
extern std::chrono::steady_clock::time_point g_pending_restore_seek_deadline;

inline constexpr int kMaxBgDownloads = 2;

extern std::atomic<bool> g_history_dirty;
extern std::atomic<bool> g_counts_dirty;

extern std::string g_recording_path;
extern std::string g_recording_temp;
extern std::string g_recording_id;
extern bool g_recording_started;
extern double g_recording_duration;
extern int g_recording_expected_duration;
extern bool notify_init_done;

extern std::mutex g_play_fail_mutex;
extern std::string g_play_fail_hint;

extern std::atomic<bool> g_cover_sweep_running;
extern std::set<std::string> g_downloading;
extern std::mutex g_download_mutex;
extern std::atomic<int> g_bg_download_count;

struct NextPick
{
    Track track;
};

// ---- Playback (app_playback.cpp) ----
void handle_player_event(const std::string &event, MprisPlayer *mpris);
void stop_fade();
void resolve_audio(const std::string &video_id, const std::string &video_url,
                   const std::string &title, const std::string &artist,
                   const std::string &thumb, int expected_duration_sec,
                   bool fresh = false, std::uint64_t gen = 0);
std::string stream_container_ext(const std::string &url);
void rebuild_queue_from_source();
void prefetch_next_track();
void predownload_next_track();
void finalize_recording();
void discard_recording();
void commit_play_count();
void begin_play_track(const Track &t, int index);
void replay_current_track();
// Record a track change in the linear back/forward history. Safe to call
// every frame; it only acts when current_track_id changed.
void note_playback_navigation();
// Previous/Next with real history. Previous falls back to the active list's
// preceding row (then a restart) when the in-memory history has no earlier
// entry; Next walks the forward branch before touching the queue.
void play_previous_track();
void play_next_track();
bool maybe_start_endless_refill();
void consume_endless_results();
// Swap the search-result fallback queue for the song station when it arrives.
void consume_search_radio();
// Apply the visible Radio station to Up Next without interrupting playback.
void consume_radio_queue_request();
void refill_queue_from_cycle();
bool select_next_track(bool allow_refill, bool consume, NextPick &out);
void adopt_fade_track(const Track &consumed, int consumed_index);
bool can_start_manual_crossfade(const Track &t);
void promote_fade_player_to_main();
void finish_manual_crossfade();
void settle_inflight_crossfade();
void start_manual_crossfade(const Track &t, int index, bool manual);
bool try_start_manual_crossfade(const Track &t, int index);
void maybe_start_crossfade();
// Reset Smart AutoMix speed/EQ state when a transition is interrupted.
void automix_reset_for_interruption();
void handle_fade_player_event(const std::string &event);
bool advance_playback(bool manual = false);
MpvPlayer *display_player();
void update_discord_presence();

// ---- Video surface (app_playback.cpp) ----
// Enter/leave the video page's playback mode. Both run on the main thread;
// the UI only raises state.video_toggle_requested / video_close_requested.
void begin_video_playback();
void end_video_playback();
void cancel_video_resolve(bool notify);
void finish_video_start();
// Main-loop side of the async backend resolve: applies a finished result to
// the idle player.
void video_preload_poll();
// Per-frame preload decision (after the surface has rendered a frame).
void video_preload_tick(bool have_frame);
// Applies a background A/V offset when it arrives.
void video_sync_poll();
// Keeps the muted video player aligned with the audible one while shown.
void video_active_tick();
// Whether the next track should also get a video once its audio starts.
extern bool g_video_follow_track;

void show_notification(const std::string &title, const std::string &body,
                       const std::string &icon_path = "");
#ifndef P100_WINDOWS
// Stop the notification worker before libnotify is torn down.
void stop_notifications();
#endif

// ---- Background workers (app_workers.cpp) ----
void cover_sweep_worker(std::vector<Track> tracks);
void maybe_sweep_missing_covers();
bool background_download(const std::string &video_id);
void background_video_download(const std::string &video_id, int max_height);

// ---- Playlist MP3 export (playlist_export.cpp) ----
// Starts the detached Python export helper (mp3 + ID3/cover).
void start_playlist_export(AppState &state, const std::string &name,
                           const std::vector<Track> &tracks,
                           const std::string &destination);
// Ask the helper to stop after the current track.
void cancel_playlist_export(AppState &state);
// Poll the helper's progress/result files (main thread, every frame).
void playlist_export_poll(AppState &state);
// Draw the modal and the non-modal progress window (main thread).
void draw_playlist_export_popup(AppState &state);
void draw_playlist_export_progress(AppState &state);
// `quiet` suppresses the backend-error toast (used by automatic retries that
// would otherwise repeat the same "no connection" warning every 30 s).
void load_recommendations(bool force = false, bool quiet = false);
// Make every in-flight Home feed fetch stale. Call before dispatching a new one
// when the session changes (sign-in) so an older worker cannot clear the
// refreshing state or publish an error after the new fetch starts.
void invalidate_home_fetch();
void artist_search_and_update(const std::string &query, int expect_id);
bool text_matches_query(const std::string &haystack, const std::string &needle);
void merge_local_search_results(const std::string &query, SearchAllResult &results);
void search_all_and_update(const std::string &query, int expect_id, bool prefetch);
void search_category_and_update(const std::string &query, int category, int expect_id);
void prefetch_hovered_track(const std::string &video_id);
// "Prefetch the world": when enabled, warm the visible list on the background
// channel whenever the page changes. Safe to call every frame.
void prefetch_visible_list_if_aggressive();
void search_suggest_and_update(const std::string &query, int expect_id);
void load_lyrics_worker(std::string track_id, int expect_seq);
// Warm the lyrics cache for upcoming queue rows without touching the panel.
void prefetch_lyrics(const std::vector<std::string> &track_ids);
// Fetch/cache YouTube chapter markers for a track and publish them for the
// seek bars when the request is still current.
void load_chapters_worker(std::string track_id, int expect_seq);
// One-time background pass: probe Unison for word/syllable timings on every
// cached line-level lyric and replace the cache entry when it has them.
void upgrade_word_timed_lyrics();

// ---- Touch / wheel input (app_input.cpp) ----
void reset_wheel_scroll();
void process_touch_click();
void handle_touch_event(const SDL_Event &event, SDL_Window *window);
void update_touch_long_press();
bool update_touch_inertia();
bool update_wheel_inertia();
void handle_wheel_event(const SDL_Event &event);
void reset_pointer_gestures();
extern double g_touch_click_time;
