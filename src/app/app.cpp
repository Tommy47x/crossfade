#include "tasks.h"
#include "shortcuts.h"
#include "tunables.h"
#include "bans.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_opengl3.h"
#include <SDL2/SDL.h>
#include <GL/gl.h>
#include <cstdio>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <queue>
#include <map>
#include <set>
#include <vector>
#include <string>
#include <sstream>
#include <cstdlib>
#include <cctype>
#include <ctime>
#include <csignal>
#ifndef P100_WINDOWS
#include <unistd.h>
#include <signal.h>
#endif
#include <filesystem>
#include <chrono>
#include <algorithm>
#include <random>
#include <cmath>
#include <unordered_set>
#include "version.h"
#include "accent.h"
#include "paths.h"
#include "ytdlp.h"
#include "mpvplayer.h"
#include "video_surface.h"
#include "local_audio.h"
#include "crossfade.h"
#include "ui.h"
#include "ui_kbd.h"
#include "ui_backdrop.h"
#include "texture.h"
#include "mpris.h"
#include "ui_notify.h"
#include "updater.h"
#include "library.h"
#include "diagnostics.h"
#include "writeback.h"
#include "discord_rpc.h"
#include "power.h"
#include "app_internal.h"
#include "auto_sync.h"
#include "warm_start.h"
#include "data_transfer.h"
#include "session.h"
#include "calibration.h"

// ---- libnotify (Linux) / toast notifications (Windows) ----
#ifndef P100_WINDOWS
#include <libnotify/notify.h>
#include <gio/gio.h>
#else
#include "notifications.h"
#include <SDL_syswm.h>
#include <windows.h>
#include <dwmapi.h>
#include <uxtheme.h>
// Resource ids from win32/crossfade.rc (the app icon variants).
#define P100_APP_ICON 101
#define P100_APP_ICON_LIGHT 102
#endif

// DLOG / DNOW live in app_internal.h so the split app modules share them.

// SDL's modifier bits (KMOD_CTRL = 0xC0, KMOD_SHIFT = 0x3, ...) are not the
// ShortcutMods bitmask the shortcut table and the keyboard-navigation layer
// use (Ctrl = 1, Shift = 2, Alt = 4). Convert at the event boundary.
static uint32_t shortcut_mods_from_sdl(SDL_Keymod mod)
{
    uint32_t out = 0;
    if (mod & KMOD_CTRL)
        out |= SHORTCUT_MOD_CTRL;
    if (mod & KMOD_SHIFT)
        out |= SHORTCUT_MOD_SHIFT;
    if (mod & KMOD_ALT)
        out |= SHORTCUT_MOD_ALT;
    return out;
}

// ----------------------------------------------------------------------
// Global state and player
// ----------------------------------------------------------------------
AppState g_state;
std::unique_ptr<MpvPlayer> g_player;
// MPRIS holds a reference to this pointer, so it follows player role swaps
// during crossfade (see maybe_start_crossfade).
MpvPlayer *g_player_raw = nullptr;
// Second mpv instance used to fade in the next track while the main one
// fades out; after the swap the roles reverse for the next crossfade.
std::unique_ptr<MpvPlayer> g_fade_player;
class MprisPlayer *g_mpris = nullptr;
// The main and fade player event handlers, stored so they can be re-bound
// when the two players swap roles at the end of a crossfade (each MpvPlayer
// keeps the callback it was given, but roles move between the objects).
std::function<void(const std::string &)> g_main_event_cb;
std::function<void(const std::string &)> g_fade_event_cb;
std::mutex g_data_mutex;

// SIGTERM/SIGINT request a clean shutdown (save session, stop workers, tear
// down GL) instead of leaving the process to be killed mid-write.
static volatile std::sig_atomic_t g_quit_requested = 0;
// SIGUSR1 asks the main loop to re-read the shared accent bus immediately.
// The settings app sends it after publishing a new colour; only a flag is
// touched here (no allocation or SDL/ImGui calls in a signal handler).
static volatile std::sig_atomic_t g_accent_reload = 0;
static void handle_accent_signal(int)
{
    g_accent_reload = 1;
}
// Single-instance commands delivered by the warm-start accept thread. Main
// loop values: 0 none, 1 show, 2 hide, 3 toggle, 4 quit.
static std::atomic<int> g_warm_command{0};
static std::atomic<bool> g_sdl_ready{false};
// A maximised window puts its bottom bar inside the shell's dock autohide
// input region. Track that condition so the layout can reserve a small
// inactive band and keep the transport buttons clickable.
static void update_screen_bottom_state(AppState &state, SDL_Window *window)
{
    int x = 0, y = 0, w = 0, h = 0;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &w, &h);
    const int display = SDL_GetWindowDisplayIndex(window);
    SDL_Rect bounds{};
    if (display >= 0 && SDL_GetDisplayBounds(display, &bounds) == 0)
        state.window_at_screen_bottom = (y + h >= bounds.y + bounds.h - 4);
    else
        state.window_at_screen_bottom = false;
}

static void handle_quit_signal(int)
{
    g_quit_requested = 1;
}

// Party HTTP workers call this after pushing work into the party inbox. It
// must wake SDL_WaitEventTimeout() without touching ImGui from a worker
// thread, so it posts an empty user event; the main loop then drains the
// inbox on its own thread.
static void party_wake_event()
{
    SDL_Event event{};
    event.type = SDL_USEREVENT;
    SDL_PushEvent(&event);
}

// ----------------------------------------------------------------------
// Global UI scale (Settings -> "UI scale" + per-aspect sliders).
// The layout heights below are globals so they can track the sliders live,
// and ui_px() (ui.h) scales every other explicit pixel value by the layout
// factor. FontScaleMain handles text and ScaleAllSizes the widget metrics.
// ----------------------------------------------------------------------
float g_ui_layout_scale = 1.0f; // effective layout factor (master * layout)
std::unordered_map<std::string, float> g_ui_elem; // resolved per-element multipliers
static std::string g_imgui_ini_path;

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void apply_ui_scale(const Settings &s)
{
    ui_theme_apply(s, ImGui::GetIO());
    g_ui_layout_scale = ui_m().layout_scale;
    // Low power mode uses the "motion off" profile for this session without
    // touching the user's saved animation preference.
    g_ui_animation_level = power::low_power()
                               ? 0
                               : std::max(0, std::min(3, s.animations));
    power::configure(s.low_power, s.low_power_on_battery);
    power::refresh();

    static std::unordered_map<std::string, float> s_applied_elements;
    if (s_applied_elements != s.ui_elements)
    {
        s_applied_elements = s.ui_elements;
        g_ui_elem.clear();
        for (const auto &kv : s.ui_elements)
            g_ui_elem[kv.first] = clampf(kv.second, 0.25f, 3.0f);
    }
}

std::queue<PlayRequest> g_play_queue;
std::mutex g_play_queue_mutex;
// Bumped by begin_play_track(): every selection invalidates resolves still
// in flight for an earlier selection. A slow (non-cached) resolve that
// finishes after the user/EOF moved on must not start playing its stale
// track on top of the current one.
std::atomic<std::uint64_t> g_play_generation{0};

// Pre-resolved stream URL for the upcoming track, so advancing at end of
// track doesn't wait on a network round-trip.
std::map<std::string, std::string> g_prefetched_urls; // video_id -> stream URL
std::mutex g_prefetch_mutex;

// Endless radio: one refill attempt per playing track. The result is
// published through AppState and consumed on the main thread.
bool g_endless_waiting = false;
std::string g_endless_seed;
// Crossfade state and pure decisions live in playback/crossfade.*. The mpv
// role swap and event handling stay here with the rest of the playback loop.
crossfade::State g_cf;

// Window visibility: when minimized/hidden the UI is not visible, so the
// render path is skipped entirely and the loop only wakes for events and
// low-rate housekeeping (playback, saves, MPRIS keep running).
static bool g_window_hidden = false;
// Dirty flags for the periodic persistence pass: history / play counts /
// play log only change on track starts and commits, so the 10 s save pass
// skips them (and the settings file) unless something actually changed.
std::atomic<bool> g_history_dirty{false};
std::atomic<bool> g_counts_dirty{false};

// Watchdog for the resolve path: loading is cleared by mpv's start/error
// events; if neither ever fires (worker died, backend wedged) this caps how
// long the 60 FPS spinner cadence can be pinned.
std::chrono::steady_clock::time_point g_loading_since;


// ---- Discord Rich Presence ----
// Env var wins over the Settings field so a headless/production install can
// force an id without editing settings.json.
static void discord_apply_client_id()
{
    const char *env = getenv("P100_DISCORD_CLIENT_ID");
    discord_rpc_start(env && *env ? env : g_state.settings.discord_client_id);
}

// While a crossfade runs, the incoming track lives on the helper player.
// UI/MPRIS/Discord should describe that player, not the one fading out.
MpvPlayer *display_player()
{
    if ((g_cf.pending.load() || g_cf.active.load()) && g_fade_player &&
        g_state.crossfade_progress >= 0.5f)
        return g_fade_player.get();
    return g_player.get();
}

void update_discord_presence()
{
    DiscordPresence p;
    p.active = g_state.playing && !g_state.current_track_id.empty();
    p.title = g_state.current_title;
    p.artist = g_state.current_artist;
    p.image_url = g_state.current_thumbnail_url;
    if (p.active)
    {
        MpvPlayer *dp = display_player();
        const double dur = dp ? dp->cached_duration() : 0.0;
        const double pos = dp ? std::max(0.0, dp->cached_time_pos()) : 0.0;
        if (dur > 0.0)
        {
            const long long now_ts = (long long)time(nullptr);
            p.start_ts = now_ts - (long long)pos;
            p.end_ts = p.start_ts + (long long)dur;
        }
    }
    discord_rpc_update(p);
}

// Cancel an in-flight crossfade: restore the main player's volume and
// silence/stop the helper. Safe to call when no fade is running.
bool g_endless_attempted = false;

// Fresh stream re-resolution after an uncached track fails to load.
bool g_force_fresh_resolve = false;
int g_play_retry_count = 0;

// Path of the in-progress stream recording (empty when not recording).
std::string g_recording_path; // final destination
std::string g_recording_temp; // where mpv is writing right now
std::string g_recording_id;
// Source duration of the track being recorded (mpv's "duration" property of
// the remote stream), captured after its start event. Compared against the
// finished recording's duration before it's accepted into the cache.
bool g_recording_started = false;
double g_recording_duration = 0.0;
// Duration from the track's metadata (independent of whatever stream the
// backend handed us). A stream whose length differs wildly from this is a
// different song, even if mpv reports its own duration consistently.
int g_recording_expected_duration = 0;
bool notify_init_done = false;

// Session-restore seek that had to wait for the demuxer cache: seeking past
// the cached region would leave a hole in the stream recording, so the jump
// is issued once the target is covered (or when the deadline passes).
double g_pending_restore_seek = -1.0;
std::string g_pending_restore_seek_id;
std::uint64_t g_pending_restore_seek_gen = 0;
std::chrono::steady_clock::time_point g_pending_restore_seek_deadline;

// ----------------------------------------------------------------------
// Notification helper
// ----------------------------------------------------------------------
#ifndef P100_WINDOWS
namespace
{
struct NotifyRequest
{
    std::string title;
    std::string body;
    std::string icon;
};

std::mutex g_notify_mutex;
std::condition_variable g_notify_cv;
std::deque<NotifyRequest> g_notify_queue;
bool g_notify_stop = false;
bool g_notify_started = false;
std::thread g_notify_thread;
// Cache for the notification-daemon presence check (see below).
std::atomic<long long> g_notify_checked_ms{-1};
std::atomic<int> g_notify_present{-1};

// True when something owns org.freedesktop.Notifications on the session bus.
// A minimal window-manager setup (dwm + no notification daemon) has no owner,
// and libnotify's show call then waits for D-Bus activation -- blocking the
// caller for the full activation timeout on every track. Cache the answer and
// re-check periodically so starting a daemon later just works.
bool notification_daemon_present()
{
    const long long now =
        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const long long last = g_notify_checked_ms.load(std::memory_order_relaxed);
    const int cached = g_notify_present.load(std::memory_order_relaxed);
    const long long ttl = cached == 1 ? 60000 : 30000;
    if (last >= 0 && now - last < ttl)
        return cached == 1;

    bool has = false;
    GError *error = nullptr;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (bus)
    {
        GVariant *reply = g_dbus_connection_call_sync(
            bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "NameHasOwner",
            g_variant_new("(s)", "org.freedesktop.Notifications"),
            G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &error);
        if (reply)
        {
            gboolean owned = FALSE;
            g_variant_get(reply, "(b)", &owned);
            has = owned != FALSE;
            g_variant_unref(reply);
        }
        g_object_unref(bus);
    }
    if (error)
        g_error_free(error);
    g_notify_present.store(has ? 1 : 0, std::memory_order_relaxed);
    g_notify_checked_ms.store(now, std::memory_order_relaxed);
    return has;
}

// Every toast is shown here, never on the UI thread: a slow or missing daemon
// must not stall the main loop (which is what made track changes hang).
void notification_worker()
{
    NotifyNotification *n = nullptr;
    for (;;)
    {
        NotifyRequest req;
        {
            std::unique_lock<std::mutex> lock(g_notify_mutex);
            g_notify_cv.wait(lock, [] { return g_notify_stop || !g_notify_queue.empty(); });
            if (g_notify_queue.empty())
                break; // stop requested
            req = std::move(g_notify_queue.front());
            g_notify_queue.pop_front();
        }
        if (!notification_daemon_present())
            continue;

        const char *icon = req.icon.empty() ? nullptr : req.icon.c_str();
        if (!n)
            n = notify_notification_new(req.title.c_str(), req.body.c_str(), icon);
        else
            notify_notification_update(n, req.title.c_str(), req.body.c_str(), icon);
        notify_notification_set_timeout(
            n, (int)(tunable("ui.notification_timeout_sec") * 1000.0f));

        GError *error = nullptr;
        if (!notify_notification_show(n, &error))
        {
            if (error && strstr(error->message, "MaxNotificationsExceeded") == nullptr)
                fprintf(stderr, "Notification error: %s\n", error->message);
            if (error)
                g_error_free(error);
            // The service may have vanished between the check and the call;
            // forget the cached "present" so the next toast re-checks instead
            // of blocking on a dead daemon.
            g_notify_checked_ms.store(-1, std::memory_order_relaxed);
        }
    }
    if (n)
        g_object_unref(n);
}
} // namespace

void stop_notifications()
{
    {
        std::lock_guard<std::mutex> lock(g_notify_mutex);
        g_notify_stop = true;
        g_notify_queue.clear();
    }
    g_notify_cv.notify_all();
    if (g_notify_thread.joinable())
        g_notify_thread.join();
}
#endif

void show_notification(const std::string &title, const std::string &body, const std::string &icon_path)
{
    if (!notify_init_done || !g_state.settings.show_notifications)
        return;

#ifdef P100_WINDOWS
    // The Windows implementation runs on its own worker thread; the icon is a
    // cached cover file or a freedesktop icon name (ignored there).
    win_notify::Toast toast;
    toast.title = title;
    toast.body = body;
    toast.image = icon_path;
    win_notify::show(toast);
#else
    // Queue and return immediately; the worker owns libnotify and checks for a
    // notification daemon before touching D-Bus.
    {
        std::lock_guard<std::mutex> lock(g_notify_mutex);
        if (!g_notify_started)
        {
            g_notify_started = true;
            g_notify_thread = std::thread(notification_worker);
        }
        if (g_notify_queue.size() < 16)
            g_notify_queue.push_back({title, body, icon_path});
    }
    g_notify_cv.notify_one();
#endif
}

// ----------------------------------------------------------------------
// Playlist helpers. Returns an immutable snapshot of the current source
// list. Network-populated lists are shared_ptrs swapped atomically by
// worker threads, so callers get a stable copy they can hold across
// frames. Main-thread vectors (liked, playlists, history, downloads)
// are wrapped with a non-owning alias (alias_of).
// ----------------------------------------------------------------------
// Materialize the active source list into the single global queue. A UI play
// action sets queue_replace_from_source; this runs once before the pending
// track is resolved. The current track is played directly and the rest of the
// list becomes Up Next, so manual skips and natural advances share one order.
// ----------------------------------------------------------------------
// Background audio resolver
// ----------------------------------------------------------------------
// Why the last stream resolve failed (classified backend error), consumed by
// the mpv error handler to give the "Playback failed" toast a real reason.
std::mutex g_play_fail_mutex;
std::string g_play_fail_hint;

// Resolve upcoming stream URLs ahead of time so clicking a track or reaching
// the end of the current one starts without the ~2-4s extraction round-trip.
// Covers the next few queue/playlist entries plus the heads of freshly
// loaded lists (search results, radio, home). URLs are probed by the backend
// before being returned, so a cached entry here is a playable one.
//
// One serialized worker on the main backend channel instead of a thread per
// track: resolves run one at a time (self-throttled), never touch the play
// channel a user click depends on, and `cancel_search_id` aborts the
// remaining entries the moment a newer search supersedes them.
// Warm stream URLs one at a time. The backend handles commands serially, so
// firing ten independent prefetch threads (as prefetch_urls_for does) can put
// a user's "start this station" request behind a long queue. This variant
// keeps at most one speculative resolve in flight and stops as soon as the
// caller's request token changes.
// The tracks playback will touch next: the head of the single global queue.
// Cover sweep: a downloaded track's album cover is fetched the first time a
// row showing it is drawn, so one transient failure (offline moment, network
// hiccup) leaves it permanently blank -- the texture loader only retries a
// failed URL while that row is on screen and its backoff has expired. This
// sweep re-fetches missing covers for every downloaded track in the
// background; it is stat-only when everything is already cached.
std::atomic<bool> g_cover_sweep_running{false};
// Full downloads currently running (video_id -> nothing). Guards against
// stacking duplicate downloads for the same track.
std::set<std::string> g_downloading;
std::mutex g_download_mutex;

// Download a track fully into the audio cache in the background. Used to
// pre-fetch the *next* track (so advancing always starts from disk, Spotify
// style) and to repair recordings invalidated by seeks/skips.
// At most this many yt-dlp downloads run at once. Each is a Python
// subprocess (CPU + network burst); letting a track change fan out several
// concurrently stole noticeable power, and the losers of the race get
// retried on the next predownload pass anyway.
std::atomic<int> g_bg_download_count{0};

// While the current song plays, make sure the next one will start from the
// local cache: resolve its URL and pull down the whole file in the
// background (a few MB, seconds at typical bandwidth).
// Container extension for a resolved stream URL (mpv stream-record writes
// the raw stream, so the label must match the mime type). The result is a
// best-effort guess: finalize_recording() re-checks the finished bytes with
// sniff_audio_container_ext() and renames to the real container if wrong.
// The current stream played through to the end: keep the recording and
// write its metadata sidecar (off-thread; the fetch is network-bound).
// A track was skipped/stopped before finishing: drop the partial recording.
// If the track had actually started playing (not an instant skip-through),
// repair it in the background so the cache still ends up with the song.
// ----------------------------------------------------------------------
// Data fetchers
// ----------------------------------------------------------------------
// Lyrics: disk cache first (works offline, including for tracks playing
// from the local audio cache), then a metadata-only backend request that
// asks for the lyrics alone -- no stream resolution, no downloads.
// Start one endless-radio refill when the remaining queue/source is short.
// Returns true if a refill is loading (or was already in flight).
// Append deduped endless-radio results to the queue. When playback already
// stopped at the end of the source list, start the first new entry now.
// Refill the single global queue from the source-list snapshot used for
// repeat-all / shuffle. Manual "Play next" pins and guest requests already in
// the queue are not part of the cycle; they were one-shot entries.
// Decide what plays next without starting it: the head of the global queue.
// `allow_refill` lets natural/manual advance wrap the source cycle when repeat
// is on. Returns false when playback should stop.
// Shared per-track bookkeeping for a fade transition. The helper player's
// events are not routed through the main "start" handler, so metadata,
// history, MPRIS and the notification are updated here when the fade begins.
// A manual skip can crossfade only while audio is actually playing and the
// target already exists as a complete file in the local audio cache.
// Promote the helper player (the track that faded in) to be the main player
// and retire the outgoing one. Shared by timer-driven manual fades and by
// selections that arrive while a fade is already in flight.
// Finish a timer-driven manual fade: promote the incoming helper player to
// be the main player and retire the (cut-short) outgoing one.
// A manual selection (track click, queue row, next/prev) arrived while a
// crossfade is already in flight. Settle that transition first: otherwise
// the helper player can keep playing the old "next" track while the new
// selection is loaded into the main player, leaving an orphaned player the
// app no longer tracks.
// Returns true when the transition was handed to a manual crossfade; false
// means the caller should fall back to the normal instant track switch.
// Advance playback: pop the head of the single global queue. Manual skips and
// natural end-of-track use exactly the same order, so guest requests can no
// longer be stranded by pressing Next.
static const char *tab_name(Tab t)
{
    switch (t)
    {
    case Tab::Home: return "Home";
    case Tab::Downloads: return "Downloads";
    case Tab::Radio: return "Radio";
    case Tab::Liked: return "Liked";
    case Tab::Playlists: return "Playlists";
    case Tab::Albums: return "Albums";
    case Tab::Artists: return "Artists";
    case Tab::History: return "History";
    case Tab::Stats: return "Stats";
    case Tab::Queue: return "Queue";
    case Tab::Album: return "Album";
    case Tab::Artist: return "Artist";
    case Tab::Podcasts: return "Podcasts";
    case Tab::Settings: return "Settings";
    case Tab::YouTube: return "YouTube";
    case Tab::Party: return "Party";
    case Tab::Studio: return "Studio";
    }
    return "?";
}

// Built on demand by the diagnostics bundle; cheap enough to compose from the
// current state whenever the user clicks Copy/Save.
static std::string app_context_summary()
{
    std::ostringstream out;
    const Settings &st = g_state.settings;
    out << "tab: " << tab_name(g_state.current_tab) << "\n"
        << "source: " << playlist_source_name(g_state.current_playlist_source) << "\n"
        << "playing: " << (g_state.playing.load() ? 1 : 0)
        << " loading: " << (g_state.loading.load() ? 1 : 0)
        << " window_hidden: " << (g_window_hidden ? 1 : 0) << "\n"
        << "track: " << g_state.current_title << " - " << g_state.current_artist
        << " [" << g_state.current_track_id << "] index=" << g_state.current_track_index << "\n"
        << "status: " << g_state.status_text << "\n"
        << "queue: " << g_state.play_queue.size()
        << " crossfade: ";
    if (g_cf.active.load())
        out << "active progress=" << g_state.crossfade_progress;
    else if (g_cf.pending.load())
        out << "pending";
    else
        out << "off";
    out << "\n"
        << "counts: liked=" << g_state.liked_tracks.size()
        << " history=" << g_state.playback_history.size()
        << " playlists=" << g_state.playlists.size()
        << " downloads=" << g_state.downloaded_tracks.size()
        << " play_counts=" << g_state.play_counts.size() << "\n"
        << "settings: crossfade=" << (st.crossfade_enabled ? 1 : 0)
        << "/" << st.crossfade_sec
        << "s automix=" << (st.automix_enabled ? 1 : 0)
        << " normalization=" << (st.volume_normalization ? 1 : 0)
        << " low_power=" << (st.low_power ? 1 : 0)
        << " warm_start=" << (st.warm_start ? 1 : 0)
        << "/" << st.warm_start_mode
        << " warm_close_hides=" << (st.warm_close_hides ? 1 : 0)
        << " diagnostics_history=" << (st.diagnostics_history ? 1 : 0)
        << " browser=" << st.ytdl_browser
        << " auth=" << st.auth_mode
        << " day_mode=" << (st.day_mode ? 1 : 0)
        << " ui_scale=" << st.ui_scale << "\n";
    const BackendError status = g_state.backend_status_snapshot();
    if (status)
        out << "backend_error: " << status.message << "\n";
    if (party_running())
    {
        const PartyStatus ps = party_status();
        out << "party: reach=" << (ps.public_reach ? "public" : "lan")
            << " tunnel=" << (int)ps.tunnel_state << " guests=" << ps.guests;
        if (!ps.url.empty())
        {
            // Log the origin/prefix only: never the join token.
            const size_t join = ps.url.find("/j/");
            out << " url=" << (join == std::string::npos ? ps.url : ps.url.substr(0, join));
        }
        out << "\n";
    }
    return out.str();
}

// Fast frame budget (ms) while animating, handling input or showing video.
// The user's max_refresh_hz setting caps it; 0 follows the current display's
// refresh rate. Playback and idle budgets are separate and unaffected.
static int display_refresh_hz(const Settings &settings, SDL_Window *window)
{
    if (settings.max_refresh_hz != 0)
        return settings.max_refresh_hz;

    static int cached_hz = 0;
    static std::chrono::steady_clock::time_point cached_at{};
    const auto now = std::chrono::steady_clock::now();
    if (cached_hz == 0 || now - cached_at > std::chrono::seconds(2))
    {
        cached_hz = 60;
        SDL_DisplayMode mode{};
        const int index = SDL_GetWindowDisplayIndex(window);
        if (index >= 0 && SDL_GetCurrentDisplayMode(index, &mode) == 0 &&
            mode.refresh_rate > 1.0f)
            cached_hz = (int)(mode.refresh_rate + 0.5f);
        cached_at = now;
    }
    return cached_hz;
}

static long long active_frame_ms(const Settings &settings, SDL_Window *window)
{
    const int hz = std::max(30, std::min(240, display_refresh_hz(settings, window)));
    return std::max<long long>(4, 1000 / hz);
}

// ----------------------------------------------------------------------
// Main
// ----------------------------------------------------------------------
#ifdef P100_WINDOWS
// Keep the native window chrome in step with the UI theme: caption/border
// colours on Windows 11, DarkMode_Explorer on Windows 10, plus the icon
// variant that reads on the current taskbar colour.
static void apply_window_chrome(SDL_Window *window)
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info))
        return;
    HWND hwnd = info.info.win.window;
    const bool light_ui = ui_theme_is_light();

    // The taskbar follows the system mode, the caption follows the app mode
    // (Windows 10) or the UI theme (Windows 11).
    bool light_system = false, light_apps = true;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                      KEY_QUERY_VALUE, &key) == ERROR_SUCCESS)
    {
        DWORD value = 0, size = sizeof(value), type = 0;
        if (RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, &type, (BYTE *)&value, &size) ==
            ERROR_SUCCESS)
            light_system = value != 0;
        value = 0;
        size = sizeof(value);
        if (RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, &type, (BYTE *)&value, &size) ==
            ERROR_SUCCESS)
            light_apps = value != 0;
        RegCloseKey(key);
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    auto load_icon = [inst](int res_id, int cx, int cy) -> HICON {
        HICON icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(res_id), IMAGE_ICON, cx, cy,
                                       LR_SHARED);
        if (!icon)
            icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(res_id), IMAGE_ICON, 0, 0,
                                     LR_DEFAULTSIZE | LR_SHARED);
        return icon;
    };

    const UiColors &c = ui_c();
    auto cref = [](const ImVec4 &v) -> DWORD {
        return (DWORD)((BYTE)(v.z * 255.0f) << 16) | ((BYTE)(v.y * 255.0f) << 8) |
               (BYTE)(v.x * 255.0f);
    };
    DWORD caption = cref(c.bg);
    DWORD caption_text = cref(c.text);
    DWORD border_color = cref(c.border);
    BOOL dark = light_ui ? FALSE : TRUE;
    // Windows 11: colour the caption to match the app.
    const bool win11 = SUCCEEDED(DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption)));
    if (win11)
    {
        DwmSetWindowAttribute(hwnd, 36, &caption_text, sizeof(caption_text));
        DwmSetWindowAttribute(hwnd, 34, &border_color, sizeof(border_color));
    }
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    // Windows 10 styles its frame border from the window theme.
    SetWindowTheme(hwnd, light_ui ? nullptr : L"DarkMode_Explorer", nullptr);

    // Two variants of the mark: the white-ribbon one for dark surfaces and the
    // dark-ribbon one for light surfaces. The caption and the taskbar can have
    // different backgrounds, so they get their own copy.
    const bool caption_light = win11 ? light_ui : light_apps;
    HICON icon_big = load_icon(light_system ? P100_APP_ICON_LIGHT : P100_APP_ICON,
                               GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    HICON icon_small = load_icon(caption_light ? P100_APP_ICON_LIGHT : P100_APP_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    if (icon_big)
    {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon_big);
        SetClassLongPtrW(hwnd, GCLP_HICON, (LONG_PTR)icon_big);
    }
    if (icon_small)
    {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icon_small);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL2, (LPARAM)icon_small);
        SetClassLongPtrW(hwnd, GCLP_HICONSM, (LONG_PTR)icon_small);
    }

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~WS_EX_DLGMODALFRAME);

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}
#endif

// "Accent follows the cover": drive g_accent from the playing track's
// dominant colour, lifted the same way the ambient backdrop lifts it so the
// two always agree. Runs once a frame; only re-derives the palette when the
// sampled colour actually changes. Falls back to the normal accent when the
// option is off, the track is paused, or the cover has no usable colour.
static void apply_cover_accent(AppState &state)
{
    static bool s_active = false;
    static ImVec4 s_shown(-1.0f, -1.0f, -1.0f, 1.0f);
    static bool s_have_shown = false;
    static ImVec4 s_default(110.0f / 255.0f, 178.0f / 255.0f, 1.0f, 1.0f);
    static bool s_default_valid = false;

    auto diff = [](const ImVec4 &a, const ImVec4 &b) {
        return std::max({std::fabs(a.x - b.x), std::fabs(a.y - b.y),
                         std::fabs(a.z - b.z)});
    };

    ImVec4 target;
    bool have = false;
    if (state.settings.accent_from_cover && state.playing &&
        !state.current_thumbnail_url.empty())
    {
        const TextureColor cover = texture_dominant_color(state.current_thumbnail_url);
        if (cover.ready && cover.valid)
        {
            target = ImVec4(cover.r, cover.g, cover.b, 1.0f);
            have = true;
        }
        // During an automatic crossfade the incoming cover is already
        // published, so blending the two dominant colours over the same
        // 34-66% window as the backdrop keeps the accent moving with the
        // audio instead of snapping at the hand-off.
        if (have && state.crossfade_active && state.crossfade_seconds > 0.15f &&
            !state.crossfade_from_track.thumbnail_url.empty())
        {
            const TextureColor from =
                texture_dominant_color(state.crossfade_from_track.thumbnail_url);
            if (from.ready && from.valid)
            {
                float t = (state.crossfade_progress - 0.34f) / 0.32f;
                t = std::max(0.0f, std::min(1.0f, t));
                t = t * t * (3.0f - 2.0f * t); // smoothstep
                target.x = from.r + (cover.r - from.r) * t;
                target.y = from.g + (cover.g - from.g) * t;
                target.z = from.b + (cover.b - from.b) * t;
            }
        }
    }
    // We own the accent while a cover drives it *and* while it glides back
    // to the configured colour, so pausing/stopping no longer snaps.
    if (!have && !s_active)
        return;

    if (!have)
    {
        if (!s_default_valid)
        {
            s_default = accent_default_color(state.settings);
            s_default_valid = true;
        }
        else if (s_have_shown && diff(g_accent, s_shown) > 0.01f &&
                 diff(g_accent, s_default) > 0.01f)
        {
            // Settings/nightly roll changed the accent while we were
            // returning; adopt it instead of dragging the UI back.
            s_default = g_accent;
            s_shown = g_accent;
        }
        target = s_default;
    }
    else
    {
        s_default_valid = false;

        // Lift dark artwork toward a usable highlight, matching ui_backdrop.cpp's
        // glow_tint(). Greyscale covers are already rejected by `valid`.
        const float peak = std::max({target.x, target.y, target.z});
        if (peak > 0.001f && peak < 0.76f)
        {
            const float k = 0.76f / peak;
            target.x = std::min(1.0f, target.x * k);
            target.y = std::min(1.0f, target.y * k);
            target.z = std::min(1.0f, target.z * k);
        }
    }

    // Glide instead of snapping: a track change (or a crossfade hand-off)
    // used to recolour the whole UI in one frame, which read as a flash.
    if (!s_active || !s_have_shown)
    {
        // First cover: start from the current accent so the entrance is a
        // fade too, not a jump.
        s_shown = g_accent;
        s_have_shown = true;
    }
    s_active = true;
    float dt = ImGui::GetIO().DeltaTime;
    if (!(dt > 0.0f) || dt > 0.1f)
        dt = 1.0f / 60.0f;
    const float k = 1.0f - std::exp(-dt * 3.2f); // ~0.7 s to settle
    ImVec4 next(s_shown.x + (target.x - s_shown.x) * k,
                s_shown.y + (target.y - s_shown.y) * k,
                s_shown.z + (target.z - s_shown.z) * k, 1.0f);
    const float dist = std::max({std::fabs(next.x - target.x),
                                 std::fabs(next.y - target.y),
                                 std::fabs(next.z - target.z)});
    const bool settled = dist < 0.004f;
    if (settled)
        next = target;
    else
    {
        ui_anim_request();
        state.repaint_requested = true;
    }
    s_shown = next;
    accent_set_base(next);
    ui_theme_refresh_accent();

    if (!have && settled)
    {
        // Landed exactly on the configured accent; hand control back so the
        // 60 s refresh and the settings picker own it again.
        s_active = false;
        s_have_shown = false;
        s_default_valid = false;
        state.repaint_requested = true;
    }
}

int app_run(int argc, char **argv)
{
    bool autoplay_last = false;
    bool cli_low_power = false;
    bool warm_flag = false;
    bool new_instance = false;
    bool quit_flag = false;
    bool toggle_flag = false;
    bool cli_mute = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--version")
        {
            std::printf("%s\n", CROSSFADE_VERSION);
            return 0;
        }
        if (arg == "--autoplay-last")
            autoplay_last = true;
        if (arg == "--low-power")
            cli_low_power = true;
        if (arg == "--warm")
            warm_flag = true;
        if (arg == "--new-instance")
            new_instance = true;
        if (arg == "--quit")
            quit_flag = true;
        if (arg == "--toggle")
            toggle_flag = true;
        if (arg == "--mute")
            cli_mute = true;
    }

    diagnostics::start_boot_clock();
    // ---- Load settings (needed to know whether single-instance is enabled) ----
    g_state.settings = load_settings();
    set_lyrics_translation_language(g_state.settings.lyrics_translation_language);
    bans_load();

    // Warm start: hand the command to a resident instance and exit without
    // touching SDL/GL/the backend or creating cache directories.
    if (quit_flag)
    {
        warm_start::send(warm_start::Command::Quit);
        return 0;
    }
    if (!new_instance)
    {
        if (toggle_flag)
        {
            if (warm_start::send(warm_start::Command::Toggle))
                return 0;
        }
        else if (warm_start::send(warm_start::Command::Show))
            return 0;
    }

    diagnostics::set_history_enabled(g_state.settings.diagnostics_history);
    tasks::set_history_enabled(g_state.settings.diagnostics_history);
    diagnostics::set_context_provider([]() { return app_context_summary(); });
    diagnostics::mark("settings");

    DLOG("boot: app_run at %lld", DNOW());
    ensure_cache_dir();
    if (cli_low_power)
        power::set_cli_override(true);
    power::configure(g_state.settings.low_power, g_state.settings.low_power_on_battery);
    power::refresh();
    diagnostics::init();
    const bool safe_mode = diagnostics::safe_mode_requested() || g_state.settings.safe_mode;
    if (safe_mode)
    {
        // Override in memory only: the user's saved preferences stay intact.
        g_state.settings.backdrop_shader = false;
        g_state.settings.album_backdrop = false;
        g_state.settings.warm_stream_resolver = false;
        diagnostics::log("app", "safe mode enabled");
    }
    writeback_set_enabled(g_state.settings.server_sync && !backend_is_guest());
    discord_apply_client_id();

    // Apply an update the user downloaded but never restarted for. This runs
    // before SDL, the window, the warm-start server and the backend exist, so
    // replacing the running binary and then exec'ing it is safe.
    updater::apply_staged_at_startup(argc, argv, safe_mode);

    const bool start_hidden = warm_flag;
    const bool serve_warm = !new_instance && (warm_flag || g_state.settings.warm_start);
    if (serve_warm)
    {
        std::string warm_error;
        if (!warm_start::start_server([](warm_start::Command cmd) {
                int value = 1;
                switch (cmd)
                {
                case warm_start::Command::Show: value = 1; break;
                case warm_start::Command::Hide: value = 2; break;
                case warm_start::Command::Toggle: value = 3; break;
                case warm_start::Command::Quit: value = 4; break;
                }
                g_warm_command.store(value, std::memory_order_release);
                if (g_sdl_ready.load(std::memory_order_relaxed))
                {
                    SDL_Event ev{};
                    ev.type = SDL_USEREVENT;
                    SDL_PushEvent(&ev);
                }
            }, warm_error))
            DLOG("warm start unavailable: %s", warm_error.c_str());
        else
            DLOG("warm start: listening on %s", warm_start::socket_path().c_str());
    }

    // Bootstrap the Python backend in parallel with the rest of startup. It
    // takes ~1 s of Python imports; waiting for it here used to dominate boot.
    set_ytdl_browser(g_state.settings.ytdl_browser);
    set_auth_mode(g_state.settings.auth_mode);
    set_warm_stream_resolver(g_state.settings.warm_stream_resolver);
    set_python_backend_enabled(g_state.settings.python_backend_enabled);
    const int warm_keep = std::max(0, std::min(2, g_state.settings.warm_start_mode));
    const bool defer_backend = start_hidden && warm_keep == 2;
    set_backend_deferred(defer_backend);

    std::atomic<int> backend_boot_state{0}; // 0 starting, 1 ready, -1 failed
    std::thread backend_boot_thread;
    auto start_backend_async = [&](bool main_only) {
        if (backend_boot_thread.joinable())
            backend_boot_thread.join();
        set_optional_backends_enabled(!main_only);
        backend_boot_state.store(0, std::memory_order_release);
        backend_boot_thread = std::thread([&backend_boot_state]() {
            backend_boot_state.store(start_backend() ? 1 : -1, std::memory_order_release);
            diagnostics::mark("backend-main");
        });
    };
    if (!defer_backend)
        start_backend_async((start_hidden && warm_keep == 1) ||
                            g_state.settings.low_memory_mode);

    // SQLite + saved-data loading runs in parallel with SDL/GL window setup.
    // It costs ~160 ms and does not touch UI or graphics state.
    std::thread data_boot_thread([]() {
        std::string library_error;
        if (!library::init(library_error))
        {
            std::fprintf(stderr, "Library database unavailable, using legacy JSON: %s\n",
                         library_error.c_str());
            diagnostics::log("library", "DB unavailable, using legacy JSON: " + library_error);
        }
        else
        {
            diagnostics::log("library", "SQLite library ready");
        }

        g_state.liked_tracks = load_liked_tracks();
        g_state.saved_albums = load_saved_albums();
        g_state.saved_artists = load_saved_artists();
        g_state.playback_history = load_playback_history();
        g_state.play_counts = load_play_counts();
        g_state.play_log = load_play_log();
        bans_filter_tracks(g_state.liked_tracks);
        bans_filter_tracks(g_state.playback_history);

        auto names = get_playlist_names();
        for (const auto &name : names)
        {
            Playlist pl;
            pl.name = name;
            pl.tracks = load_playlist_tracks(name);
            bans_filter_tracks(pl.tracks);
            g_state.playlists.push_back(pl);
        }
    });

    // Early graphics failures still need to tear down the background workers
    // and join every thread before app_run returns.
    auto fatal_exit = [&](int code) {
        cancel_backend_startup();
        if (backend_boot_thread.joinable())
            backend_boot_thread.join();
        if (data_boot_thread.joinable())
            data_boot_thread.join();
        stop_backend();
        warm_start::stop_server();
        return code;
    };

    // ---- Accent colour (custom setting, system portal or daily fallback) ----
    update_accent(g_state.settings);
    diagnostics::mark("accent");

    // ---- desktop notifications ----
#ifdef P100_WINDOWS
    {
        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        notify_init_done = win_notify::init("Crossfade.Music", "Crossfade", exe_path);
    }
#else
    notify_init("crossfade");
    notify_init_done = true;
#endif
    {
        const std::string msg = data_transfer::take_result_message();
        if (!msg.empty())
            show_notification("crossfade data", msg);
    }

    // ---- SDL init ----
    // Touch is translated to ImGui input manually (tap/scroll/long-press),
    // so suppress SDL's synthetic touch-to-mouse events.
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    // This hint only exists in SDL 2.0.22+; the release builder uses Ubuntu
    // 22.04's SDL 2.0.20 to keep the glibc floor at 2.35. On older SDL the
    // event loop already treats a close-triggered SDL_QUIT as a hide in warm
    // mode, so no workaround is needed there.
#if SDL_VERSION_ATLEAST(2, 0, 22)
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
#endif
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER);
    g_sdl_ready.store(true, std::memory_order_relaxed);
    diagnostics::mark("sdl");
    party_init();
    party_set_wake(party_wake_event);
    roomeq::init();
    roomeq::restore_saved(g_state);
    roomeq::set_wake(party_wake_event);
    updater::init(party_wake_event,
                  []() { g_state.quit_requested.store(true); },
                  g_state.settings.check_for_updates && !safe_mode && !power::low_power());
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);

    SDL_WindowFlags window_flags = (SDL_WindowFlags)(
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (start_hidden)
        window_flags = (SDL_WindowFlags)(window_flags | SDL_WINDOW_HIDDEN);
    // Optional launch size (P100_WINDOW_SIZE=1920x1080). Screenshots, tiling
    // window managers and HiDPI laptops all want a size the fixed default
    // cannot express; values are clamped to something usable.
    int win_w = 1280, win_h = 820;
    if (const char *size = getenv("P100_WINDOW_SIZE"))
    {
        int w = 0, h = 0;
        if (std::sscanf(size, "%dx%d", &w, &h) == 2)
        {
            win_w = std::max(860, std::min(w, 7680));
            win_h = std::max(600, std::min(h, 4320));
        }
    }
    SDL_Window *window = SDL_CreateWindow("crossfade",
                                          SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, win_w,
                                          win_h, window_flags);
    if (!window)
    {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return fatal_exit(1);
    }
    SDL_SetWindowMinimumSize(window, 860, 600);
    update_screen_bottom_state(g_state, window);
    g_window_hidden = start_hidden;
    diagnostics::mark("window");
    SDL_GLContext gl_context = SDL_GL_CreateContext(window);
    if (!gl_context)
    {
        fprintf(stderr, "OpenGL 3.2 core context unavailable: %s\n", SDL_GetError());
        return fatal_exit(1);
    }
    SDL_GL_MakeCurrent(window, gl_context);
    SDL_GL_SetSwapInterval(1);
    diagnostics::mark("gl-context");

    // Saved data is ready now (the loader ran in parallel with window/GL
    // setup); main-thread consumers can use it safely.
    if (data_boot_thread.joinable())
        data_boot_thread.join();
    diagnostics::mark("data");

    // ---- Load up-next queue and recent searches ----
    g_state.play_queue = load_play_queue();
    // Persisted rows came from the single global queue; keep guest requests
    // ahead of them instead of treating the whole restored list as "Play
    // next" pins.
    for (Track &t : g_state.play_queue)
        t.from_queue_source = true;
    bans_filter_tracks(g_state.play_queue);
    g_state.search_recent = load_search_recent();

    // ---- Load session ----
    load_session(g_state);

    // ---- ImGui init ----
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    diagnostics::mark("imgui");
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Keep window layout in the same place as the rest of the user data so
    // it travels with a copied ~/.config/p100.
    g_imgui_ini_path = p100_config_path("imgui.ini");
    io.IniFilename = g_imgui_ini_path.c_str();
    // Touch taps jitter: two taps on the same row easily exceed the default
    // 6 px window, which would make double-tap start unreliable.
    io.MouseDoubleClickMaxDist = 48.0f;
#ifdef P100_WINDOWS
    // ImGui's 300 ms default is shorter than many users' Windows double-click
    // setting. Follow the OS value so a normal double-click is not split into
    // two single clicks (which made track rows feel like they needed 3 clicks).
    {
        const UINT os_ms = GetDoubleClickTime();
        if (os_ms >= 200 && os_ms <= 900)
            io.MouseDoubleClickTime = (float)os_ms / 1000.0f;
    }
#else
    io.MouseDoubleClickTime = 0.5f;
#endif

    ui_theme_init_fonts(io, p100_asset_dir() + "/fonts");
    g_state.title_font = g_ui_fonts.semibold;

    apply_ui_scale(g_state.settings);
    diagnostics::mark("theme-fonts");

    // ---- Backends ----
    ImGui_ImplSDL2_InitForOpenGL(window, gl_context);
    if (!ImGui_ImplOpenGL3_Init("#version 130"))
    {
        fprintf(stderr,
                "OpenGL 3.2+ is required (found no working GL driver). "
                "Update your GPU driver or use a machine with hardware/llvmpipe OpenGL.\n");
        return fatal_exit(1);
    }
    diagnostics::mark("imgui-backend");

    // mpv's render thread asks for a frame when video is playing; post a user
    // event so SDL_WaitEventTimeout() returns and the frame is presented on
    // the next render pass (the callback runs off the main thread).
    video_surface().set_wake_callback([]()
    {
        SDL_Event ev{};
        ev.type = SDL_USEREVENT;
        SDL_PushEvent(&ev);
    });

    // ---- Mpv ----
    // Download cache cap (0 = unlimited). Re-applied live when the user
    // changes the combo in Settings.
    set_audio_cache_cap((double)g_state.settings.download_cap_gb * 1024.0 * 1024.0 * 1024.0);
    // Cap eviction prefers your least-listened songs: rank cached tracks by
    // their play count (0 for never-played), oldest file breaks ties.
    set_audio_cache_rank([](const std::string &video_id) -> int
    {
        auto it = g_state.play_counts.find(video_id);
        return it != g_state.play_counts.end() ? it->second : 0;
    });
    g_player = std::make_unique<MpvPlayer>(g_state.settings.ytdl_browser);
    g_player_raw = g_player.get();
    g_fade_player = std::make_unique<MpvPlayer>(g_state.settings.ytdl_browser);
    if (cli_mute)
    {
        g_player->set_muted(true);
        g_fade_player->set_muted(true);
    }
    // The helper player fades in the next track during a crossfade. Its
    // only routed event is "start": from that moment the outgoing track's
    // "end" promotes the helper instead of advancing normally. Errors/stop
    // abort the in-flight transition cleanly.
    g_fade_event_cb = [](const std::string &event)
    {
        handle_fade_player_event(event);
    };
    g_fade_player->set_event_callback(g_fade_event_cb);
    diagnostics::mark("mpv");

    ui_notify_set_open_settings([]()
    {
        ui_activate_tab(g_state, Tab::Settings);
    });

    start_writeback_worker();

    // The backend keeps booting in the background: the UI comes up now and
    // the session-restore resolve waits for readiness on its worker thread.

    // Recordings interrupted by a crash/quit are dead weight in .tmp.
    cleanup_incomplete_recordings();

    // Load the last radio station (and warm its first tracks) so the Radio
    // tab is usable immediately. With no cache, build a station from the
    // user's most-played songs in the background.
    ui_radio_init(g_state);

    // ---- MPRIS (Linux) / System Media Transport Controls (Windows) ----
    void *native_window = nullptr;
#ifdef P100_WINDOWS
    SDL_SysWMinfo wm_info;
    SDL_VERSION(&wm_info.version);
    if (SDL_GetWindowWMInfo(window, &wm_info))
        native_window = (void *)wm_info.info.win.window;
    apply_window_chrome(window);
#endif
    auto mpris = std::make_unique<MprisPlayer>(g_state, g_player_raw, native_window);
    g_mpris = mpris.get();
    diagnostics::mark("mpris");

    // ---- Session restore ----
    if (g_state.session_restore_pending)
    {
        const auto &r = g_state.session_restore;
        g_state.current_playlist_source = playlist_source_from_name(r.source);
        // A search is a transient view, not a place to return to: always land
        // on Home instead of replaying the last query.
        if (g_state.current_playlist_source == PlaylistSource::SEARCH)
            g_state.current_playlist_source = PlaylistSource::HOME;
    if (g_state.current_playlist_source == PlaylistSource::PLAYLIST && !r.playlist_name.empty())
    {
        for (int i = 0; i < (int)g_state.playlists.size(); ++i)
            if (g_state.playlists[i].name == r.playlist_name)
            {
                g_state.selected_playlist_index = i;
                break;
            }
    }
        g_state.search_buffer[0] = '\0';
        g_state.current_title = r.track_title;
        g_state.current_artist = r.track_artist;
        // Saved artwork is only a hint: it may have been copied from another
        // row while the session was being written. Re-derive it from the
        // restored track id before the first frame is painted.
        g_state.current_thumbnail_url =
            authoritative_thumbnail_url(r.track_id, r.track_thumbnail);
        g_state.current_track_id = r.track_id;
        g_state.current_album_id = r.track_album_id;
        g_state.current_artist_id = r.track_artist_id;
        if (g_state.current_album_id.empty() && g_state.current_playlist_source == PlaylistSource::ALBUM)
            g_state.current_album_id = g_state.album_browse_id;
        if (g_state.current_artist_id.empty() && g_state.current_playlist_source == PlaylistSource::ARTIST)
            g_state.current_artist_id = g_state.artist_browse_id;
        g_state.current_track_url = r.track_url;
        g_state.current_track_index = r.index;
        g_state.status_text = "Restoring session...";
        // Seed the play/pause intent from the saved state now (not when the
        // track finishes resolving) so a click during the resolve window is
        // not overwritten later.
        g_state.playing = r.playing || autoplay_last;
        g_state.loading = true;
        g_loading_since = std::chrono::steady_clock::now();
        g_state.pending_manual_play = true;
        g_state.pending_play_url = playable_track_url(r.track_id, r.track_url);
        g_state.pending_play_title = r.track_title;
        g_state.pending_play_artist = r.track_artist;
        g_state.pending_play_thumbnail_url = g_state.current_thumbnail_url;
        g_state.pending_play_duration_sec = 0; // session state has no duration
        g_state.pending_video_id = r.track_id;
        g_state.pending_video_url = playable_track_url(r.track_id, r.track_url);
    }

    ui_history_init(g_state);
    diagnostics::mark("session-restore");

    g_state.home_refreshing = !defer_backend;
    if (!defer_backend)
        tasks::spawn("recommendations", []() { load_recommendations(false); });

#ifndef P100_WINDOWS
    std::signal(SIGTERM, handle_quit_signal);
    std::signal(SIGINT, handle_quit_signal);
    // A backend worker that dies leaves its stdin pipe with no reader; a
    // later command write would deliver SIGPIPE and take the whole app down.
    std::signal(SIGPIPE, SIG_IGN);
    // No SA_RESTART: the signal must interrupt SDL_WaitEventTimeout() so the
    // recolour lands on the next iteration instead of after the idle tick.
    {
        struct sigaction sa{};
        sa.sa_handler = handle_accent_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGUSR1, &sa, nullptr);
    }
#endif

    // ---- Event callback ----
    g_main_event_cb = [&mpris](const std::string &event)
    { handle_player_event(event, mpris.get()); };
    g_player->set_event_callback(g_main_event_cb);

    // ---- Ultra‑low‑power main loop ----
    // The render rate is capped per activity level instead of tracking the
    // input clock:
    //   * scroll easing / loading spinner → 60 FPS (visible motion)
    //   * steady playback                 → ~10 FPS (only the seek bar
    //     moves, a fraction of a pixel per frame -- 10 FPS is visually
    //     identical to 60 for that and costs ~6x less CPU)
    //   * fully idle                      → repaint only when a real event
    //     arrives, a thumbnail lands, or background data is published (a
    //     ~1 s periodic tick is the safety net for anything unflagged, and
    //     it keeps MPRIS / media-key commands from lagging more than a
    //     second since glib callbacks only run at the top of the loop).
    // SDL_WaitEventTimeout() parks the thread in the kernel between frames,
    // so a full ImGui layout + GL redraw does NOT run every ~1 ms merely
    // because media is playing. That was the dominant CPU/GPU drain: the
    // loop below used wait_ms=1 while playing, i.e. a fresh layout + swap
    // on every wakeup.
    bool running = true;
    bool first_frame_done = false;
    bool show_demo = false;
    bool backend_boot_reported = false;
    bool defer_play = start_hidden && !autoplay_last;

    auto hide_window = [&]() {
        DLOG("warm start: window hidden (process stays resident)");
        SDL_HideWindow(window);
        g_window_hidden = true;
        if (warm_keep == 2)
        {
            cancel_backend_startup();
            if (backend_boot_thread.joinable())
                backend_boot_thread.join();
            stop_backend();
            set_backend_deferred(true);
            backend_boot_state.store(0, std::memory_order_release);
            g_state.home_refreshing = false;
        }
    };
    auto show_window = [&]() {
        DLOG("warm start: showing window");
        SDL_ShowWindow(window);
        SDL_RestoreWindow(window);
        SDL_RaiseWindow(window);
        DLOG("warm start: shown at %lld", DNOW());
        g_window_hidden = false;
        defer_play = false;

        const int boot_state = backend_boot_state.load(std::memory_order_acquire);
        const bool boot_pending = boot_state == 0 && backend_boot_thread.joinable();
        // Bring up a backend that was parked on purpose (UI-only mode) or one
        // that failed to boot. An autostart launched at login can run before
        // the network is up, and the backend boot (OAuth token refresh, DNS)
        // could fail then; previously nothing retried it, so the session sat
        // on "backend not running" until the app was restarted.
        const bool want_start = boot_state < 0 || (warm_keep == 2 && !boot_pending) ||
                                (!boot_pending && !backend_running());
        bool home_failed_now = false;
        {
            std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
            home_failed_now = g_state.home_failed;
        }
        if (want_start)
        {
            set_backend_deferred(false);
            start_backend_async((warm_keep == 1) ||
                                g_state.settings.low_memory_mode);
            backend_boot_reported = false;
            {
                std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                g_state.home_failed = false;
            }
            invalidate_home_fetch();
            g_state.home_refreshing = true;
            tasks::spawn("recommendations", []() { load_recommendations(false, true); });
        }
        else if (!boot_pending && home_failed_now && !g_state.home_refreshing)
        {
            // The backend is healthy but the first feed request happened
            // before the network came up. Retry as soon as the user actually
            // looks at the window instead of leaving a stale error on Home.
            {
                std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                g_state.home_failed = false;
            }
            invalidate_home_fetch();
            g_state.home_refreshing = true;
            tasks::spawn("recommendations", []() { load_recommendations(false, true); });
        }
        g_state.repaint_requested = true;
    };

    auto last_save_time = std::chrono::steady_clock::now();
    auto last_frame_time = last_save_time;
    auto next_frame = last_save_time;
    auto last_activity_time = last_save_time;

    // Baseline for the auth-file watcher: signing in (in-app helper, the
    // crossfade-login command or another process) replaces browser.json /
    // browseroauth.json while the app is running.
    std::filesystem::file_time_type last_auth_mtime{};
    bool last_auth_mtime_known = false;
    {
        std::error_code ec;
        last_auth_mtime = std::filesystem::last_write_time(backend_auth_file_path(), ec);
        last_auth_mtime_known = !ec;
    }

    diagnostics::mark("loop");
    diagnostics::start_watchdog();
    DLOG("boot: loop at %lld", DNOW());
    while (running && !g_quit_requested && !g_state.quit_requested.load())
    {
        // Tell the hang watchdog this thread is alive. If the loop stops
        // advancing (deadlock or a synchronous backend call on the UI thread),
        // the watchdog dumps the stuck stack after a minute.
        diagnostics::heartbeat();
        // Single-instance commands from the warm-start socket.
        if (int warm_cmd = g_warm_command.exchange(0, std::memory_order_acquire))
        {
            if (warm_cmd == 4)
                break; // quit
            const bool want_show = warm_cmd == 1 || (warm_cmd == 3 && g_window_hidden);
            if (want_show)
                show_window();
            else
                hide_window();
            continue;
        }
        // Report a backend startup failure once we know it; the UI is already
        // up at this point, so this only updates the banner/toast.
        if (!backend_boot_reported && backend_boot_state.load(std::memory_order_acquire) != 0)
        {
            backend_boot_reported = true;
            if (backend_boot_state.load(std::memory_order_acquire) < 0)
            {
                fprintf(stderr, "Failed to start backend.\n");
                BackendError err = take_backend_error();
                if (!err)
                {
                    err.kind = BackendErrKind::Backend;
                    err.message = "The YouTube Music backend failed to start. "
                                  "Check the auth file in Settings.";
                }
                ui_notify_backend_error(err);
                g_state.set_backend_status(err);
                g_state.repaint_requested = true;
            }
        }
        // One-time repair for downloaded sidecars written from the old
        // truncated yt-dlp capture (title only, no artist/cover). Local data
        // is applied even offline; backend lookups wait for the backend.
        static bool metadata_repair_started = false;
        if (!metadata_repair_started &&
            backend_boot_state.load(std::memory_order_acquire) != 0)
        {
            metadata_repair_started = true;
            start_download_metadata_repair(g_state,
                                           backend_running() && !power::low_power());
        }
        // One-time upgrade of line-synced lyrics caches to word/syllable
        // timings when Unison has them; the normal cache hit path never
        // revisits a track.
        static bool lyrics_upgrade_started = false;
        if (!lyrics_upgrade_started &&
            backend_boot_state.load(std::memory_order_acquire) != 0 &&
            backend_running() && native_word_lyrics_available() &&
            !power::low_power())
        {
            lyrics_upgrade_started = true;
            upgrade_word_timed_lyrics();
        }
#ifndef P100_WINDOWS
        while (g_main_context_iteration(g_main_context_default(), FALSE))
        {
        }
#endif

        // Battery state is cheap to poll (cached for 30 s). A transition
        // requests one repaint so the Settings "Power" row and the frame
        // budget update immediately.
        power::refresh();
        const bool low_power = power::low_power();
        static bool s_last_low_power = low_power;
        if (low_power != s_last_low_power)
        {
            s_last_low_power = low_power;
            g_state.repaint_requested = true;
        }

        // Target frame interval for the current activity. Full 60 FPS is
        // reserved for visible animation (scroll easing, loading spinner)
        // and for a short grace period after any input: a scroll ease-out
        // is driven by frame-to-frame state, so if we drop back to the idle
        // cadence the instant the wheel stops, the remaining glide is
        // rendered at ~1 FPS and looks janky. Keeping 60 FPS for ~1 s after
        // the last event (mouse motion included, since that is what the
        // user naturally does to "wake" it) lets the ease finish smoothly.
        // Both *is_*_animating() consume their counter, so each must be
        // queried exactly once per iteration -- call them unconditionally
        // (|| would short-circuit and skip the second one's reset).
        auto now = std::chrono::steady_clock::now();

        // Roll the accent colour over at local midnight without a restart,
        // and reload immediately when the settings app signals SIGUSR1. The
        // 60 s check stays as the fallback: nobody signals the midnight roll.
        static time_t last_accent_check = 0;
        time_t wall_now = time(NULL);
        if (g_accent_reload || wall_now - last_accent_check >= 60)
        {
            const bool signalled = g_accent_reload != 0;
            g_accent_reload = 0;
            last_accent_check = wall_now;
            update_accent(g_state.settings);
            ui_theme_refresh_accent();
            if (signalled)
            {
                g_state.repaint_requested = true;
                DLOG("accent reloaded (SIGUSR1)");
            }
        }

        bool lyrics_animating = is_lyrics_animating();
        bool ui_animating = is_ui_animating();
        autosync::poll(g_state);
        // Toast motion at full rate; expiry wake-ups are handled separately
        // via ui_notify_needs_frame() in the repaint check below.
        bool notify_animating = ui_notify_animating();
        const bool auto_sync_busy = autosync::is_busy();
        bool animating = lyrics_animating || ui_animating ||
                         notify_animating;
        if (animating)
            last_activity_time = now; // keep the fast cadence until motion settles
        bool recently_active =
            (now - last_activity_time) < std::chrono::milliseconds(tunable_int("ui.activity_grace_ms"));

        long long interval_ms = tunable_int("ui.frame_idle_ms");
        // Video needs a frame every vblank (mpv's update callback also wakes
        // the loop, but this keeps the cadence honest while the surface shows
        // moving pictures).
        // The video page needs vblank cadence while it is animating, playing,
        // or preloading. Preloading at the idle cadence left the surface
        // sampling stale frames, which showed up as a stutter at the pop-up.
        const bool video_animating = g_state.video_active && g_state.video_page_alpha < 0.999f;
        const bool video_frame = (g_state.video_active && g_state.playing) || video_animating ||
                                 g_state.video_loading.load() ||
                                 g_state.video_page_alpha > 0.001f;
        if (animating || g_state.loading || recently_active ||
            g_cf.pending.load() || g_cf.active.load() || video_frame ||
            g_state.auth_login_running.load())
            interval_ms = low_power ? tunable_int("ui.frame_lp_active_ms")
                                    : active_frame_ms(g_state.settings, window);
        else if (g_state.playing)
            interval_ms = low_power ? tunable_int("ui.frame_lp_playback_ms")
                                    : tunable_int("ui.frame_playback_ms");
        else if (low_power)
            interval_ms = tunable_int("ui.frame_lp_idle_ms");
        // While the helper runs, poll progress at least a few times per second
        // without overriding the active cadence or forcing 60 FPS on its own.
        if (auto_sync_busy)
            interval_ms = std::min<long long>(interval_ms, 120);
        // Developer overlays are opt-in; while open they refresh live at 10 Hz
        // and while closed they have no effect on wakeups or rendering.
        if (g_state.show_automix_inspector || g_state.show_autosync_inspector)
            interval_ms = std::min<long long>(interval_ms, 100);

        interval_ms = std::min<long long>(interval_ms,
                                          tunable_int("ui.frame_safety_ms"));
        // Wake at the earlier of the scheduled frame and one current
        // interval from now, so a state change (play started while idle,
        // animated scroll finished) never sleeps past the next deadline.
        auto deadline = std::min(next_frame, now + std::chrono::milliseconds(interval_ms));
        long long wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (wait_ms < 0)
            wait_ms = 0;

        SDL_Event event;
        bool have_event = SDL_WaitEventTimeout(&event, (Uint32)wait_ms);

        if (have_event)
        {
            do
            {
                // Handle the full-screen lyrics shortcut before ImGui sees it.
                // Enter would otherwise also activate whatever button currently
                // has keyboard focus (e.g. Play), which was an unwanted side
                // effect when leaving the takeover. Text fields and shortcut
                // rebinding keep priority over the shortcut.
                if (event.type == SDL_KEYDOWN &&
                    g_state.rebind_shortcut_id.empty() &&
                    !ImGui::GetIO().WantTextInput && !g_state.search_editing)
                {
                    const SDL_Keymod mod = (SDL_Keymod)event.key.keysym.mod;
                    const uint32_t mods = shortcut_mods_from_sdl(mod);
                    const int key = (int)event.key.keysym.sym;
                    // Global sidebar toggle (S + Ctrl+B alias) and browser-style
                    // Alt+Left / Alt+Right history shortcuts. Handled before
                    // ImGui sees the key so focused widgets never swallow them.
                    // Fullscreen takeovers own the viewport, so the hidden shell
                    // must not react to its layout/navigation shortcuts.
                    if (!event.key.repeat && !ui_kbd::popup_open() &&
                        !ui_is_fullscreen(g_state))
                    {
                        const bool sidebar_key =
                            shortcut_matches("toggle_sidebar", key, mods) ||
                            (key == SDLK_b && (mods & SHORTCUT_MOD_CTRL) &&
                             !(mods & (SHORTCUT_MOD_SHIFT | SHORTCUT_MOD_ALT)));
                        if (sidebar_key)
                        {
                            g_state.sidebar_collapsed = !g_state.sidebar_collapsed;
                            g_state.sidebar_force_expanded = !g_state.sidebar_collapsed;
                            g_state.repaint_requested = true;
                            continue;
                        }
                        const bool alt_only =
                            (mods & SHORTCUT_MOD_ALT) &&
                            !(mods & (SHORTCUT_MOD_CTRL | SHORTCUT_MOD_SHIFT));
                        if (alt_only && (key == SDLK_LEFT || key == SDLK_RIGHT))
                        {
                            if (key == SDLK_LEFT)
                                ui_go_back(g_state);
                            else
                                ui_go_forward(g_state);
                            g_state.repaint_requested = true;
                            continue;
                        }
                    }
                    if (!event.key.repeat &&
                        (shortcut_matches("immersive_lyrics", key, mods) ||
                         (key == SDLK_KP_ENTER &&
                          shortcut_matches("immersive_lyrics", SDLK_RETURN, mods))) &&
                        !ui_kbd::has_focus())
                    {
                        static Uint32 s_last_toggle = 0;
                        const Uint32 now = SDL_GetTicks();
                        if (now - s_last_toggle > 250)
                        {
                            s_last_toggle = now;
                            ui_toggle_immersive_lyrics(g_state);
                        }
                        continue;
                    }
                    // Navigation keys are swallowed here so ImGui's own nav
                    // never sees a Tab/Enter that we already acted on.
                    const bool kbd_consumed =
                        !ui_is_fullscreen(g_state) &&
                        ui_kbd::handle_key(g_state, key, mods, event.key.repeat);
                    if (kbd_consumed)
                    {
                        g_state.repaint_requested = true;
                        continue;
                    }
                }
                ImGui_ImplSDL2_ProcessEvent(&event);
                if (event.type == SDL_QUIT)
                {
                    // Some window managers report a window close as SDL_QUIT
                    // instead of SDL_WINDOWEVENT_CLOSE. In warm mode that
                    // should hide, not kill the resident process. SIGTERM /
                    // SIGINT still exit via g_quit_requested.
                    if (serve_warm && g_state.settings.warm_close_hides &&
                        !g_quit_requested)
                        hide_window();
                    else
                        running = false;
                }
                if (event.type == SDL_USEREVENT)
                    g_state.repaint_requested = true;
                if (event.type == SDL_WINDOWEVENT)
                {
                    if (event.window.event == SDL_WINDOWEVENT_CLOSE &&
                        event.window.windowID == SDL_GetWindowID(window))
                    {
                        if (serve_warm && g_state.settings.warm_close_hides)
                        {
                            hide_window();
                            static bool s_hide_notified = false;
                            if (!s_hide_notified)
                            {
                                s_hide_notified = true;
                                show_notification(
                                    "crossfade is still running",
                                    "Use `crossfade` to reopen it, or `crossfade --quit` to stop it.");
                            }
                        }
                        else
                            running = false;
                    }
                    // Track visibility so an invisible window never burns GPU
                    // on frames nobody can see.
                    switch (event.window.event)
                    {
                    case SDL_WINDOWEVENT_MINIMIZED:
                    case SDL_WINDOWEVENT_HIDDEN:
                        g_window_hidden = true;
                        break;
                    case SDL_WINDOWEVENT_RESIZED:
                    case SDL_WINDOWEVENT_SIZE_CHANGED:
                    case SDL_WINDOWEVENT_MOVED:
                    case SDL_WINDOWEVENT_MAXIMIZED:
                        update_screen_bottom_state(g_state, window);
                        g_state.repaint_requested = true;
                        break;
                    case SDL_WINDOWEVENT_RESTORED:
                        update_screen_bottom_state(g_state, window);
                        [[fallthrough]];
                    case SDL_WINDOWEVENT_SHOWN:
                    case SDL_WINDOWEVENT_EXPOSED:
                        if (g_window_hidden)
                            g_state.repaint_requested = true;
                        g_window_hidden = false;
                        break;
                    }
                }
                // Accumulate wheel deltas ourselves — ImGui 1.87+ accumulates
                // io.MouseWheel during NewFrame() from an internal event queue,
                // which is too late for smooth_scroll_begin_frame().
                if (event.type == SDL_MOUSEWHEEL)
                    handle_wheel_event(event);

                if (event.type == SDL_MOUSEBUTTONDOWN)
                {
                    // Side mouse buttons (X1/X2, buttons 4/5) mirror browser
                    // Back/Forward when no text field is focused.
                    if (!ImGui::GetIO().WantTextInput && !ui_kbd::popup_open() &&
                        !ui_is_fullscreen(g_state))
                    {
                        if (event.button.button == SDL_BUTTON_X1)
                        {
                            ui_go_back(g_state);
                            g_state.repaint_requested = true;
                        }
                        else if (event.button.button == SDL_BUTTON_X2)
                        {
                            ui_go_forward(g_state);
                            g_state.repaint_requested = true;
                        }
                    }
                    // A click means the user is taking control; stop any
                    // momentum so the clicked target doesn't drift away.
                    reset_pointer_gestures();
                    ui_kbd::cancel_hints();
                }
                if (event.type == SDL_FINGERDOWN ||
                    event.type == SDL_FINGERMOTION ||
                    event.type == SDL_FINGERUP)
                {
                    handle_touch_event(event, window);
                }
                if (event.type == SDL_KEYDOWN)
                {
                    const SDL_Keymod mod = (SDL_Keymod)event.key.keysym.mod;
                    const SDL_Keycode key = event.key.keysym.sym;
                    const uint32_t mods = shortcut_mods_from_sdl(mod);
                    auto hit = [&](const char *id) { return shortcut_matches(id, (int)key, mods); };

                    // Settings -> Shortcuts capture: the next key becomes the
                    // binding. Esc cancels; modifier keys alone are ignored.
                    if (!g_state.rebind_shortcut_id.empty())
                    {
                        const bool modifier_key =
                            key == SDLK_LCTRL || key == SDLK_RCTRL ||
                            key == SDLK_LSHIFT || key == SDLK_RSHIFT ||
                            key == SDLK_LALT || key == SDLK_RALT ||
                            key == SDLK_LGUI || key == SDLK_RGUI;
                        if (key == SDLK_ESCAPE)
                            g_state.rebind_shortcut_id.clear();
                        else if (!modifier_key && !event.key.repeat)
                        {
                            shortcuts_set(g_state.rebind_shortcut_id.c_str(), (int)key, mods);
                            g_state.rebind_shortcut_id.clear();
                            shortcuts_save_if_dirty();
                        }
                        g_state.repaint_requested = true;
                    }
                    else if (hit("back") && !ui_kbd::popup_open())
                    {
                        if (g_state.video_theater)
                            g_state.video_theater = false;
                        else if (g_state.video_active)
                            g_state.video_close_requested = true;
                        else if (g_state.party_fullscreen)
                            g_state.party_fullscreen = false;
                        else if (g_state.lyrics_immersive)
                            g_state.lyrics_immersive = false;
                        else if (g_state.show_shortcuts)
                            g_state.show_shortcuts = false;
                        else if (g_state.current_tab != Tab::Album &&
                                 g_state.current_tab != Tab::Artist &&
                                 g_state.current_tab != Tab::Queue &&
                                 g_state.current_tab != Tab::Settings &&
                                 (g_state.search_buffer[0] || g_state.search_draft[0] ||
                                  g_state.local_search_active ||
                                  g_state.artist_search_active))
                            ui_reset_search(g_state);
                        else
                            ui_go_back(g_state);
                        g_state.repaint_requested = true;
                    }
                    else if (ui_is_fullscreen(g_state) &&
                             (hit("focus_search") || hit("focus_search_alt") ||
                              hit("settings") || hit("scroll_top") ||
                              hit("toggle_lyrics") || hit("queue") ||
                              hit("party") || hit("toggle_sidebar")))
                    {
                        // Shell-only shortcuts are disabled while fullscreen
                        // video or the lyrics takeover owns the viewport.
                    }
                    else if (hit("debug_demo"))
                    {
                        show_demo = !show_demo;
                    }
                    else if (ImGui::GetIO().WantTextInput)
                    {
                        // Let the focused text field keep the remaining keys.
                    }
                    else if (hit("toggle_lyrics"))
                    {
                        g_state.settings.lyrics_panel_open = !g_state.settings.lyrics_panel_open;
                        save_settings(g_state.settings);
                        if (g_state.settings.lyrics_panel_open)
                        {
                            g_state.lyrics_requested_id = g_state.current_track_id;
                            g_state.lyrics_refresh_requested = true;
                        }
                        g_state.repaint_requested = true;
                    }
                    else if (hit("immersive_lyrics_alt") && !event.key.repeat)
                    {
                        ui_toggle_immersive_lyrics(g_state);
                        g_state.repaint_requested = true;
                    }
                    else if (hit("toggle_video") && !event.key.repeat)
                    {
                        g_state.video_toggle_requested = true;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("video_theater") && !event.key.repeat && g_state.video_active)
                    {
                        g_state.video_theater = !g_state.video_theater;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("queue"))
                    {
                        if (g_state.current_tab != Tab::Queue)
                            ui_activate_tab(g_state, Tab::Queue);
                        g_state.repaint_requested = true;
                    }
                    else if (hit("party"))
                    {
                        ui_activate_tab(g_state, Tab::Party);
                        g_state.repaint_requested = true;
                    }
                    else if (hit("shortcut_help"))
                    {
                        g_state.show_shortcuts = !g_state.show_shortcuts;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("backend_debug"))
                    {
                        g_state.show_backend_debug = !g_state.show_backend_debug;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("native_backend_debug"))
                    {
                        g_state.show_native_backend_debug = !g_state.show_native_backend_debug;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("automix_inspector"))
                    {
                        g_state.show_automix_inspector = !g_state.show_automix_inspector;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("autosync_inspector"))
                    {
                        g_state.show_autosync_inspector = !g_state.show_autosync_inspector;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("settings"))
                    {
                        ui_activate_tab(g_state, Tab::Settings);
                        g_state.repaint_requested = true;
                    }
                    else if (hit("focus_search") || hit("focus_search_alt"))
                    {
                        if (g_state.current_tab != Tab::Home &&
                            g_state.current_tab != Tab::Downloads &&
                            g_state.current_tab != Tab::Liked &&
                            g_state.current_tab != Tab::Artists &&
                            g_state.current_tab != Tab::Playlists &&
                            g_state.current_tab != Tab::Podcasts)
                        {
                            ui_activate_tab(g_state, Tab::Home);
                        }
                        g_state.focus_search_requested = true;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("scroll_top"))
                    {
                        ui_request_scroll_top();
                        g_state.repaint_requested = true;
                    }
                    else if (hit("low_power"))
                    {
                        g_state.settings.low_power = !g_state.settings.low_power;
                        save_settings(g_state.settings);
                        apply_ui_scale(g_state.settings);
                        power::refresh();
                        const bool active = power::low_power();
                        if (!g_state.settings.low_power && active)
                            ui_notify(UiNotifyType::Info, "Low power mode",
                                      "Still on while on battery. Turn off \"On battery\" in Settings -> Power to disable.",
                                      4.0f);
                        else
                            ui_notify(UiNotifyType::Info, "Low power mode",
                                      active ? "On: lower frame rate, motion off, no speculative work."
                                             : "Off: full frame rate and prefetching.",
                                      3.0f);
                        g_state.repaint_requested = true;
                    }
                    else if (hit("play_pause") && !event.key.repeat)
                    {
                        if (g_state.playing)
                            g_state.user_pause_requested = true;
                        else
                            g_state.user_play_requested = true;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("prev_track"))
                    {
                        g_state.prev_requested = true;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("next_track"))
                    {
                        g_state.next_requested = true;
                        g_state.repaint_requested = true;
                    }
                    else if (hit("seek_back") || hit("seek_fwd") ||
                             hit("seek_back_long") || hit("seek_fwd_long"))
                    {
                        const bool back = hit("seek_back") || hit("seek_back_long");
                        const bool long_step = hit("seek_back_long") || hit("seek_fwd_long");
                        const double pos = g_player->get_property_double("time-pos");
                        const double dur = g_player->get_property_double("duration");
                        if (pos >= 0.0 && dur > 0.0)
                        {
                            const double step = long_step ? 20.0 : 5.0;
                            const double target = back ? pos - step : pos + step;
                            automix_reset_for_interruption();
                            g_player->seek(std::max(0.0, std::min(dur, target)));
                        }
                        g_state.repaint_requested = true;
                    }
                    else if (hit("vol_down") || hit("vol_up") ||
                             hit("vol_down_10") || hit("vol_up_10"))
                    {
                        const bool up = hit("vol_up") || hit("vol_up_10");
                        const double amount = (hit("vol_up_10") || hit("vol_down_10")) ? 10.0 : 5.0;
                        const bool fading = g_cf.pending.load() || g_cf.active.load();
                        const double cur = fading
                                               ? (double)g_cf.user_volume
                                               : g_player->get_property_double("volume");
                        const double vol = up ? std::min(100.0, cur + amount)
                                              : std::max(0.0, cur - amount);
                        if (fading)
                            g_cf.user_volume = (float)vol;
                        else
                            g_player->set_volume((int)vol);
                        g_state.repaint_requested = true;
                    }
                }
            } while (SDL_PollEvent(&event));

            // Any real input (wheel, motion, click, key…) restarts the
            // 60 FPS grace window so interactive feedback stays smooth.
            last_activity_time = std::chrono::steady_clock::now();
        }

        update_touch_long_press();
        process_touch_click();
        const bool touch_flinging = update_touch_inertia();
        const bool wheel_flinging = update_wheel_inertia();
        if (touch_flinging || wheel_flinging)
            last_activity_time = std::chrono::steady_clock::now();

        g_player->process_events();
        g_fade_player->process_events();
        video_sync_poll();
        if (g_state.video_active && !g_state.video_loading.load())
            video_active_tick();

        // A background worker published data and/or a decoded thumbnail is
        // waiting for a GPU upload -- force a repaint now (not at the next
        // idle tick) so the screen reflects it immediately. A toast that
        // expired while the loop was idle also requests a frame here (which
        // starts its fade-out; the fade itself flips ui_notify_animating()).
        bool repaint_now = g_state.repaint_requested.exchange(false) ||
                           has_pending_textures() || ui_notify_needs_frame();
        // While the window is hidden, repaint requests must not spin the
        // loop: textures stay queued until the window is shown again.
        const bool render_wake = repaint_now && !g_window_hidden;

        // ---- Non‑event work (frame‑paced) ----
        // Only run when a frame is due (deadline reached) or something
        // actually changed (input event, data/thumbnail arrival). Between
        // the two the thread stays parked in those wait calls above.
        now = std::chrono::steady_clock::now();
        if (!have_event && !render_wake && now < deadline)
            continue;

        {

            // Only count a listen once 10s of real playback have elapsed.
            // Wall-clock is only accumulated while playing, so pauses and
            // skipped tracks don't count.
            double frame_dt = std::chrono::duration<double>(now - last_frame_time).count();
            last_frame_time = now;
            if (g_state.playing && !g_state.listen_counted && !g_state.listen_track_id.empty())
            {
                g_state.listen_seconds += frame_dt;
                if (g_state.listen_seconds >= 10.0)
                {
                    commit_play_count();
                    g_state.listen_counted = true;
                }
            }

            // Resolve watchdog: mpv's start/error events normally clear
            // loading; don't let a wedged resolve pin the fast cadence (and
            // the spinner) forever.
            //
            // The UI sets `loading` directly when a row is clicked (it has no
            // access to this clock), so stamp the start time here on a rising
            // edge. Without that, a click on an instantly-playable cached
            // track inherits the *previous* load's timestamp and the watchdog
            // fires on the very next frame -- nagging about a stall while the
            // track is already playing.
            {
                static bool s_loading_prev = false;
                static uint64_t s_loading_seq_prev = 0;
                const bool loading_now = g_state.loading.load();
                const uint64_t seq = g_state.loading_seq.load(std::memory_order_relaxed);
                // Either a new selection arrived (seq bump, even if the flag
                // was already set) or loading rose from false: both restart
                // the clock.
                if (seq != s_loading_seq_prev || (loading_now && !s_loading_prev))
                    g_loading_since = now;
                s_loading_prev = loading_now;
                s_loading_seq_prev = seq;
            }

            if (g_state.loading &&
                std::chrono::duration<double>(now - g_loading_since).count() >
                    tunable("startup.loading_watchdog_sec"))
            {
                // A stale flag on a healthy stream should clear silently; only
                // warn when nothing is actually audible.
                const bool audible = g_player->is_playing();
                g_state.loading = false;
                g_state.status_text = audible ? "Playing" : "Ready.";
                g_state.repaint_requested = true;
                if (!audible)
                {
                    ui_notify(UiNotifyType::Warning, "Playback stalled",
                              "The track took too long to load.", 8.0f);
                }
            }

            // Update MPRIS position (only if playing)
            if (g_state.playing)
            {
                // Cached values (mpv observers drained above) -- no sync API
                // round-trip per frame.
                MpvPlayer *dp = display_player();
                const double pos = dp ? dp->cached_time_pos() : -1.0;
                if (pos >= 0)
                    mpris->update_position(pos);
                if (dp)
                    mpris->update_volume(dp->cached_volume() / 100.0);
            }

            // Append endless-radio tracks to Up Next without changing tabs.
            consume_endless_results();

            // Deferred session-restore seek: fire once the target sits inside
            // the demuxer cache (so the recording stays contiguous). Dropped
            // if the track or any user seek changed meanwhile.
            if (g_pending_restore_seek >= 0.0)
            {
                const bool same_track = g_state.current_track_id == g_pending_restore_seek_id;
                const bool untouched = g_player->seek_generation() == g_pending_restore_seek_gen;
                if (!same_track || !untouched)
                    g_pending_restore_seek = -1.0;
                else if (g_player->is_position_cached(g_pending_restore_seek) ||
                         std::chrono::steady_clock::now() >= g_pending_restore_seek_deadline)
                {
                    const double pos = g_pending_restore_seek;
                    g_pending_restore_seek = -1.0;
                    g_player->seek(pos);
                }
            }

            // A cached song landed on disk (recording finalized / sidecar
            // written / orphan swept): refresh Downloads so it shows up
            // without restarting the app.
            if (g_downloads_dirty.exchange(false))
            {
                if (g_state.downloaded_loaded)
                    load_downloaded_tracks(g_state);
                maybe_sweep_missing_covers();
                g_state.repaint_requested = true;
            }

            // The background metadata repair published what it recovered from
            // the play log / likes / history / backend. Fold it into play_log
            // here: workers never touch these UI-owned vectors.
            if (g_state.metadata_repair_pending.exchange(false))
            {
                auto recovered = std::atomic_load(&g_state.repaired_meta);
                if (recovered)
                {
                    int fixed = 0;
                    for (PlayEvent &ev : g_state.play_log)
                    {
                        auto it = recovered->find(ev.id);
                        if (it == recovered->end())
                            continue;
                        const Track &m = it->second;
                        bool changed = false;
                        if (!m.artist.empty() && m.artist != "Unknown" &&
                            m.artist != "Unknown Artist" &&
                            (ev.artist.empty() || ev.artist == "Unknown" ||
                             ev.artist == "Unknown Artist"))
                        {
                            ev.artist = m.artist;
                            changed = true;
                        }
                        if (!m.title.empty() &&
                            (ev.title.empty() || ev.title == "Unknown Track"))
                        {
                            ev.title = m.title;
                            changed = true;
                        }
                        if (!m.thumbnail_url.empty() && ev.thumbnail_url.empty())
                        {
                            ev.thumbnail_url = m.thumbnail_url;
                            changed = true;
                        }
                        if (changed)
                            ++fixed;
                    }
                    if (fixed > 0)
                    {
                        save_play_log(g_state.play_log);
                        g_state.stats_dirty = true;
                        if (g_state.current_tab != Tab::Stats)
                            rebuild_stats(g_state);
                        ui_notify(UiNotifyType::Success, "Downloaded songs repaired",
                                  std::to_string(fixed) +
                                      " play-history entries now have the right artist and cover.",
                                  4.5f);
                    }
                    g_state.repaint_requested = true;
                }
            }

            // Derived stats are refreshed for other pages (radio seeds), but
            // never while the Stats page is open: a new play must not replay
            // its entrance animation under the user.
            if (g_state.stats_dirty && g_state.current_tab != Tab::Stats)
                rebuild_stats(g_state);

            // Capture the source duration of the track being recorded (it
            // shows up shortly after the start event); finalize compares the
            // recorded file's duration against it.
            if (!g_recording_path.empty() && g_recording_started && g_recording_duration <= 0.0)
            {
                const double d = g_player->get_property_double("duration");
                if (d > 0.0)
                    g_recording_duration = d;
            }

            // A UI play action replaces Up Next with the new source list
            // before any pending resolve or crossfade decision.
            rebuild_queue_from_source();

            // A search-result song queues its station behind the selected
            // track once the fetch lands, replacing the search-list fallback.
            consume_search_radio();

            // Radio tab "Queue station": replace Up Next with the generated
            // station but leave the current song playing.
            consume_radio_queue_request();

            if (g_state.automix_reset_requested.exchange(false))
                automix_reset_for_interruption();

            // Crossfade: when the current track is about to end, append
            // the next (cached) one to mpv's playlist so audio-crossfade
            // can overlap the two. Also applies the settings value.
            maybe_start_crossfade();

            // Audio predownloads are capped (playback.bg_downloads) and can
            // fail, and the one-shot pass at track start runs before endless
            // radio has appended anything. Retry while a track plays so the
            // next song is cached before the crossfade window: otherwise the
            // fade is skipped and the transition is a hard cut.
            {
                static std::chrono::steady_clock::time_point s_last_predownload{};
                const auto now = std::chrono::steady_clock::now();
                if (g_state.playing.load() && !g_state.loading &&
                    now - s_last_predownload >= std::chrono::seconds(8))
                {
                    s_last_predownload = now;
                    predownload_next_track();
                }
            }

            // Right-click Download: start the worker requested by the UI.
            if (!g_state.download_request_id.empty())
            {
                const std::string id = g_state.download_request_id;
                const std::string title = g_state.download_request_title;
                g_state.download_request_id.clear();
                g_state.download_request_title.clear();
                background_download(id);
                ui_notify(UiNotifyType::Info, "Downloading",
                          title.empty() ? "The track will appear in Downloads when ready."
                                        : title,
                          4.0f);
                g_state.repaint_requested = true;
            }

            // "Download all" playlist batches: dispatch one track per tick
            // while respecting the background download cap, and warm lyrics +
            // artwork for each. Tracks already on disk are skipped.
            if (!g_state.download_batch.empty())
            {
                const Track t = g_state.download_batch.back();
                if (t.id.size() != 11)
                {
                    g_state.download_batch.pop_back();
                }
                else if (background_download(t.id))
                {
                    g_state.download_batch.pop_back();
                    if (!t.thumbnail_url.empty())
                        texture_info(t.thumbnail_url);
                    const std::string lyrics_id = t.id;
                    tasks::spawn("lyrics", [lyrics_id]() {
                        Lyrics lx;
                        if (load_lyrics_cache(lyrics_id, lx))
                            return;
                        if (fetch_lyrics(lyrics_id, lx))
                            save_lyrics_cache(lyrics_id, lx);
                    });
                    if (g_state.download_batch.empty())
                        ui_notify(UiNotifyType::Success, "Downloads started",
                                  (g_state.download_batch_name.empty()
                                       ? std::string("The playlist")
                                       : g_state.download_batch_name) +
                                      " is downloading with lyrics and artwork.",
                                  4.5f);
                    g_state.repaint_requested = true;
                }
                else if (!find_cached_audio_path(t.id).empty())
                {
                    g_state.download_batch.pop_back();
                    g_state.repaint_requested = true;
                }
            }

            // ---- Video surface ----
            // The UI only raises requests; entering/leaving video mode touches
            // mpv, the render surface and the recording state, so it runs
            // here on the main thread with the GL context current.
            if (g_state.video_toggle_requested)
            {
                g_state.video_toggle_requested = false;
                DLOG("video: toggle (active=%d loading=%d)",
                     (int)g_state.video_active, (int)g_state.video_loading.load());
                if (g_state.video_active || g_state.video_loading.load())
                    end_video_playback();
                else
                    begin_video_playback();
                g_state.repaint_requested = true;
            }
            if (g_state.video_close_requested)
            {
                g_state.video_close_requested = false;
                end_video_playback();
                g_state.repaint_requested = true;
            }
            // Navigating to another tab or starting a search closes the video
            // page; audio continues in the background. The search part fires
            // on the transition only: a video opened from a search result has
            // to stay up while that search is active, otherwise pressing V on
            // a found song was undone by this rule on the very next frame.
            static bool s_video_search_was_active = false;
            const bool video_search_active = g_state.search_buffer[0] != '\0' ||
                                             g_state.local_search_active;
            if (g_state.video_active &&
                (g_state.current_tab != g_state.video_tab ||
                 (video_search_active && !s_video_search_was_active) ||
                 g_state.focus_search_requested))
                g_state.video_close_requested = true;
            s_video_search_was_active = video_search_active;

            // Right-click Download video: start the background video download.
            if (!g_state.video_download_request_id.empty())
            {
                const std::string id = g_state.video_download_request_id;
                const std::string title = g_state.video_download_request_title;
                g_state.video_download_request_id.clear();
                g_state.video_download_request_title.clear();
                int h = 720;
                if (g_state.settings.video_quality == 1)
                    h = 1080;
                else if (g_state.settings.video_quality == 2)
                    h = (int)ImGui::GetIO().DisplaySize.y;
                h = std::clamp(h, 360, 1080);
                background_video_download(id, h);
                ui_notify(UiNotifyType::Info, "Downloading video",
                          title.empty() ? "It will appear in Downloads when ready." : title,
                          4.0f);
                g_state.repaint_requested = true;
            }

                        // Handle pending manual play
            {
                std::lock_guard<std::mutex> lock(g_data_mutex);
                if (!defer_play && !g_state.pending_play_url.empty())
                {
                    // A click/next/queue pick can land mid-crossfade. Settle
                    // that fade before resolving the new track so the helper
                    // player cannot be left playing an orphaned track.
                    settle_inflight_crossfade();
                    // A new track while the video page is up: the normal audio
                    // path starts it (audio must never stop), and its video is
                    // preloaded on the idle player once the audio is running.
                    if (g_state.video_loading.load())
                        cancel_video_resolve(false);
                    g_video_follow_track = g_state.video_active;
                    bool fade_started = false;
                    // Optional skip crossfade for track clicks (scope >= 1).
                    // Session restore never takes this path because the main
                    // player is not audible yet, which can_start_manual_crossfade
                    // requires.
                    if (g_state.settings.skip_crossfade_enabled &&
                        g_state.settings.skip_crossfade_scope >= 1 &&
                        g_state.pending_manual_play.load())
                    {
                        Track target;
                        target.id = g_state.pending_video_id;
                        target.title = g_state.pending_play_title;
                        target.artist = g_state.pending_play_artist;
                        target.thumbnail_url = g_state.pending_play_thumbnail_url;
                        target.url = g_state.pending_play_url;
                        target.album_id = g_state.current_album_id;
                        target.artist_id = g_state.current_artist_id;
                        if (auto playlist = get_playlist(g_state))
                        {
                            for (const auto &row : *playlist)
                            {
                                if (row.id == target.id)
                                {
                                    target.duration_sec = row.duration_sec;
                                    target.album_id = row.album_id;
                                    target.artist_id = row.artist_id;
                                    break;
                                }
                            }
                        }
                        if (try_start_manual_crossfade(target, g_state.current_track_index))
                        {
                            g_force_fresh_resolve = false;
                            g_state.pending_play_url.clear();
                            g_state.pending_manual_play = false;
                            fade_started = true;
                        }
                    }

                    if (!fade_started)
                    {
                        const bool fresh = g_force_fresh_resolve;
                        g_force_fresh_resolve = false;
                        if (!fresh)
                            g_play_retry_count = 0;
                        DLOG("spawn resolve id=%s url=%s%s", g_state.pending_video_id.c_str(),
                             g_state.pending_play_url.c_str(), fresh ? " (fresh)" : "");
                        const std::string pending_id = g_state.pending_video_id;
                        const std::string pending_url = g_state.pending_video_url;
                        const std::string pending_title = g_state.pending_play_title;
                        const std::string pending_artist = g_state.pending_play_artist;
                        const std::string pending_thumb = g_state.pending_play_thumbnail_url;
                        const int pending_duration = g_state.pending_play_duration_sec;
                        // Bump the generation when we actually commit to a new
                        // resolve. ui_play_track() does not bump it (only the
                        // natural-advance path via begin_play_track() does), so
                        // without this a slow non-cached resolve for a previous
                        // selection could finish after the user clicks a new
                        // track and play the wrong song over the right one.
                        const std::uint64_t pending_gen = g_play_generation.fetch_add(1) + 1;
                        tasks::spawn("resolve", [pending_id, pending_url, pending_title, pending_artist,
                                      pending_thumb, pending_duration, fresh, pending_gen]() {
                            resolve_audio(pending_id, pending_url, pending_title,
                                          pending_artist, pending_thumb, pending_duration,
                                          fresh, pending_gen);
                        });
                        g_state.pending_play_url.clear();
                    }
                }
            }

            // Consume resolved audio
            {
                std::lock_guard<std::mutex> lock(g_play_queue_mutex);
                while (!g_play_queue.empty())
                {
                    PlayRequest req = std::move(g_play_queue.front());
                    g_play_queue.pop();

                    // A newer selection superseded this resolve (slow
                    // non-cached extraction finishing after the user clicked
                    // again or the old track hit EOF): drop it instead of
                    // replacing the track that is actually wanted now.
                    if (req.gen != g_play_generation.load())
                    {
                        DLOG("drop stale play request id=%s (gen %llu, now %llu)",
                             req.id.c_str(),
                             (unsigned long long)req.gen,
                             (unsigned long long)g_play_generation.load());
                        continue;
                    }

                    // A crossfade may have started while this resolve was in
                    // flight (the non-cached target takes a network round-trip).
                    // Settle it first so the helper player doesn't keep playing
                    // a stale "next" track underneath this request.
                    if (g_cf.pending.load() || g_cf.active.load())
                        settle_inflight_crossfade();

                    // Anything still recording here was skipped, not
                    // finished (finished tracks are finalized in the "end"
                    // handler), so drop the partial file.
                    discard_recording();

                    if (req.remote)
                    {
                        std::string ext = stream_container_ext(req.path);
                        // Both paths "" out when the cache dirs can't be
                        // created; play without recording instead of writing
                        // into a directory that doesn't exist.
                        g_recording_temp = recorded_audio_temp_path(req.id, ext);
                        g_recording_path = g_recording_temp.empty() ? ""
                                                                    : recorded_audio_path(req.id, ext);
                        if (g_recording_temp.empty() || g_recording_path.empty())
                        {
                            fprintf(stderr, "Recording disabled for %s (cache dir unavailable)\n",
                                    req.id.c_str());
                            g_recording_temp.clear();
                            g_recording_path.clear();
                            g_recording_id.clear();
                            g_recording_expected_duration = 0;
                            g_player->set_stream_record("");
                        }
                        else
                        {
                            g_recording_id = req.id;
                            g_recording_started = false;
                            g_recording_duration = 0.0;
                            g_recording_expected_duration = req.expected_duration_sec;
                            // Record into the .tmp subdir (not scanned by
                            // Downloads) and move it into place on finish.
                            g_player->set_stream_record(g_recording_temp);
                        }
                    }
                    else
                    {
                        g_player->set_stream_record("");
                    }

                    g_player->play(req.path);
                    // For a normal (non-restore) play, the intent is simply
                    // "play". During a session restore the intent was seeded
                    // from the saved state at startup (and may have been
                    // changed by a play/pause click while resolving), so it
                    // must not be clobbered here.
                    if (!g_state.session_restore_pending)
                        g_state.playing = true;
                    // Keep loading=true until mpv's START_FILE event so a
                    // failed (non-cached) stream still has loading set and the
                    // error-retry path can fire. START_FILE clears it.
                    g_state.status_text = g_state.playing ? "Playing" : "Paused";
                }
            }

            // Queue panel: start a row immediately (it leaves the queue).
            if (g_state.queue_play_index >= 0)
            {
                const int qi = g_state.queue_play_index;
                g_state.queue_play_index = -1;
                if (qi >= 0 && qi < (int)g_state.play_queue.size())
                {
                    Track next = g_state.play_queue[qi];
                    // Starting a queue row consumes it and everything before
                    // it; those entries were skipped by the host.
                    g_state.play_queue.erase(g_state.play_queue.begin(),
                                             g_state.play_queue.begin() + qi + 1);
                    g_state.queue_dirty = true;
                    if (g_state.settings.skip_crossfade_enabled &&
                        g_state.settings.skip_crossfade_scope >= 2 &&
                        try_start_manual_crossfade(next, -1))
                    {
                        // Skip fade started; the queue bookkeeping above is
                        // already done.
                    }
                    else
                    {
                        begin_play_track(next, -1);
                    }
                }
            }

            // UI volume edits: during a fade this updates the target used by
            // both players' ramp, so the slider never fights the gain curve.
            if (g_state.volume_request >= 0)
            {
                const int v = std::clamp(g_state.volume_request, 0, 100);
                g_state.volume_request = -1;
                g_cf.user_volume = (float)v;
                if (!(g_cf.pending.load() || g_cf.active.load()))
                    g_player->set_volume(v);
                g_state.repaint_requested = true;
            }

            // Next / Prev. Both walk the linear back/forward history; Next
            // falls through to the queue once there is no forward entry.
            if (g_state.next_requested)
            {
                g_state.next_requested = false;
                play_next_track();
            }
            if (g_state.prev_requested)
            {
                g_state.prev_requested = false;
                play_previous_track();
            }
            // Track changes can come from a click, a crossfade, the queue or
            // the navigation above; record them in one place.
            note_playback_navigation();

            // Refresh
            if (g_state.refresh_requested)
            {
                g_state.refresh_requested = false;
                invalidate_home_fetch();
                g_state.home_refreshing = true;
                g_state.status_text = "Loading...";
                tasks::spawn("recommendations-refresh", []() { load_recommendations(true); });
            }

            // Network recovery: an autostart/warm instance booted before the
            // network was up fails its first feed request. While the window
            // is visible, retry quietly with backoff instead of leaving a
            // stale "no connection" error until the user hits Retry.
            {
                static bool s_home_retry_armed = false;
                static std::chrono::steady_clock::time_point s_home_retry_at{};
                bool home_failed;
                {
                    std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                    home_failed = g_state.home_failed;
                }
                const BackendError status = g_state.backend_status_snapshot();
                const bool retryable =
                    home_failed && !g_state.home_refreshing && !g_window_hidden &&
                    status.kind == BackendErrKind::Network;
                const auto retry_now = std::chrono::steady_clock::now();
                if (!retryable)
                {
                    s_home_retry_armed = false;
                }
                else if (!s_home_retry_armed)
                {
                    s_home_retry_armed = true;
                    s_home_retry_at = retry_now + std::chrono::seconds(tunable_int("home.retry_first_sec"));
                }
                else if (retry_now >= s_home_retry_at)
                {
                    s_home_retry_at = retry_now + std::chrono::seconds(tunable_int("home.retry_next_sec"));
                    {
                        std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                        g_state.home_failed = false;
                    }
                    invalidate_home_fetch();
                    g_state.home_refreshing = true;
                    tasks::spawn("recommendations-retry",
                                 []() { load_recommendations(false, true); });
                }
            }

            // Search: the UI debounces and snapshots the query; we run the
            // actual fetch here on a worker and publish results atomically,
            // discarding stale responses via search_id.
            //
            // Only one search worker runs at a time. The backend answers one
            // command per round trip, so stacking a worker per keystroke made
            // the query the user stopped on wait behind every abandoned one.
            // While a search is in flight, search_dirty stays set and the
            // newest query is dispatched the moment the worker finishes.
            if (g_state.search_dirty && !g_state.search_worker_active.load())
            {
                g_state.search_dirty = false;
                std::string query = g_state.queued_search;
                int expect_id = g_state.search_id;
                const bool prefetch = g_state.queued_search_prefetch;
                g_state.search_worker_id.store(expect_id);
                g_state.search_worker_active.store(true);
                tasks::spawn("search", [query, expect_id, prefetch]() {
                    // Reset on scope exit so a thrown/early-returning worker
                    // can never wedge the coalescing gate shut.
                    struct Release
                    {
                        ~Release()
                        {
                            g_state.search_worker_active.store(false);
                            g_state.repaint_requested = true;
                        }
                    } release;
                    search_all_and_update(query, expect_id, prefetch);
                });
            }

            // Albums/Artists chips: the two-request search page only carries
            // a few rows per category, so the first visit tops that shelf up
            // with a filtered fetch. Deferred while the main search is still
            // running so its publish cannot overwrite the fuller shelf.
            {
                const int category = g_state.search_category_dirty.load();
                if (category != 0 && !g_state.search_loading.load() &&
                    !g_state.search_worker_active.load())
                {
                    g_state.search_category_dirty.store(0);
                    std::string query(g_state.search_buffer);
                    int expect_id = g_state.search_id;
                    g_state.search_loading.store(true);
                    tasks::spawn("search-category", [query, category, expect_id]() {
                        search_category_and_update(query, category, expect_id);
                    });
                }
            }

            // Typeahead: the UI debounces the query; the worker fetches query
            // suggestions plus YouTube's recommended items for the dropdown.
            if (g_state.search_suggest_dirty)
            {
                g_state.search_suggest_dirty = false;
                std::string query = g_state.queued_search_suggest;
                int expect_id = g_state.search_suggest_id;
                tasks::spawn("search-suggest", [query, expect_id]() {
                    search_suggest_and_update(query, expect_id);
                });
            }

            // Row hover: after a short dwell on a list row, warm its stream
            // URL so the click resolves from cache instead of a ~2 s yt-dlp
            // extraction. One speculative resolve at a time.
            {
                if (!g_state.hovered_track_id.empty() &&
                    ImGui::GetFrameCount() - g_state.hovered_track_frame > 2)
                    g_state.hovered_track_id.clear(); // pointer left the list
                static std::string s_hover_warmed;
                const std::string &hovered = g_state.hovered_track_id;
                if (hovered.empty())
                    s_hover_warmed.clear(); // re-hovering may retry a failed warm
                else if (hovered != s_hover_warmed &&
                         ImGui::GetTime() - g_state.hovered_track_since >= 0.15)
                {
                    // prefetch_hovered_track() queues the id when another
                    // resolve is running, so nothing is lost here.
                    prefetch_hovered_track(hovered);
                    s_hover_warmed = hovered;
                }
            }

            // Search hero: warm the intent match as soon as it is published,
            // without waiting for a hover. Deduplicated by id.
            {
                auto top = std::atomic_load(&g_state.search_top);
                static std::string s_top_prefetched;
                if (top && top->kind == TopKind::Song && !top->id.empty() &&
                    top->id != s_top_prefetched)
                {
                    s_top_prefetched = top->id;
                    prefetch_hovered_track(top->id);
                }
            }

            // "Prefetch the world": warm the whole visible list, not just the
            // hovered row, on the background meta channel.
            prefetch_visible_list_if_aggressive();
            if (g_state.backend_restart_requested)
            {
                // Settings toggled the Python backend. Tear the helper
                // processes down (or bring them back) without touching the UI
                // thread; start_backend() spawns nothing when it is off.
                g_state.backend_restart_requested = false;
                cancel_backend_startup();
                if (backend_boot_thread.joinable())
                    backend_boot_thread.join();
                stop_backend();
                set_python_backend_enabled(g_state.settings.python_backend_enabled);
                set_optional_backends_enabled(!g_state.settings.low_memory_mode);
                const bool started = start_backend();
                backend_boot_state.store(started ? 1 : -1, std::memory_order_release);
                backend_boot_reported = false;
                take_backend_error();
                g_state.set_backend_status(BackendError{});
                g_state.repaint_requested = true;
            }
            if (g_state.auth_refresh_requested)
            {
                g_state.auth_refresh_requested = false;
                cancel_backend_startup();
                if (backend_boot_thread.joinable())
                    backend_boot_thread.join();
                stop_backend();
                const bool started = start_backend();
                backend_boot_state.store(started ? 1 : -1,
                                         std::memory_order_release);
                backend_boot_reported = false;
                if (started)
                {
                    // The sign-in toast is the success message; drop errors left
                    // over from tearing down the old backend so Settings and the
                    // next fetch do not report a contradictory "Backend not
                    // running".
                    take_backend_error();
                    g_state.set_backend_status(BackendError{});
                    // Any fetch started before the restart is now stale and must
                    // not clear the refreshing flag or publish an old feed.
                    invalidate_home_fetch();
                    if (!backend_is_guest())
                    {
                        // The account-scoped caches belong to the previous
                        // session. Clearing them prevents a just-signed-in user
                        // from seeing the anonymous/generic Home feed or the
                        // previous account's playlists for the next hour.
                        clear_recommendations_cache();
                        clear_youtube_playlist_caches();
                        // Keep the list that is already on screen. The fresh
                        // account feed replaces it when it arrives; clearing it
                        // here made a real sign-in (and, before the runtime-auth
                        // fix, every auth mtime change) flash an empty
                        // "Refreshing your feed" page.
                        {
                            std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                            g_state.home_failed = false;
                            g_state.home_error_msg.clear();
                        }
                        // The guest-mode guards may have marked account data
                        // as loaded; let the newly signed-in backend refill it.
                        {
                            std::lock_guard<std::recursive_mutex> lock(g_state.podcast_mutex);
                            g_state.podcast_library_loaded = false;
                        }
                        {
                            std::lock_guard<std::recursive_mutex> lock(g_state.youtube_mutex);
                            g_state.youtube_playlists.clear();
                            std::atomic_store(
                                &g_state.youtube_playlist_tracks,
                                std::make_shared<const std::vector<Track>>());
                            g_state.youtube_playlist_loaded_id.clear();
                            g_state.youtube_playlist_refreshed_id.clear();
                            g_state.youtube_playlist_failed_id.clear();
                            g_state.youtube_playlist_error_msg.clear();
                            g_state.youtube_playlist_loading_id.clear();
                            g_state.youtube_playlist_request.fetch_add(
                                1, std::memory_order_relaxed);
                            g_state.youtube_playlist_loading = false;
                            g_state.youtube_playlist_loaded_from_cache = false;
                            g_state.youtube_playlists_request.fetch_add(
                                1, std::memory_order_relaxed);
                            g_state.youtube_playlists_loading = false;
                            g_state.youtube_playlists_loaded = false;
                            g_state.youtube_playlists_refreshed = false;
                            g_state.youtube_playlists_retry_at = 0.0;
                            g_state.youtube_playlist_contents_precaching = false;
                            g_state.youtube_playlist_contents_precached = false;
                        }
                    }
                    // Fresh session: pull the personalized Home feed again. Force
                    // it past the disk cache so a feed cached while the session
                    // was effectively anonymous can never survive a sign-in.
                    // Only show the loading placeholder when there is no list
                    // to keep; otherwise this refresh stays invisible.
                    const auto current_home = std::atomic_load(&g_state.recommendations);
                    const bool have_home = current_home && !current_home->empty();
                    g_state.home_refreshing = !have_home;
                    g_state.home_loading_more = false;
                    g_state.home_has_more = true;
                    tasks::spawn("recommendations",
                                 []() { load_recommendations(true, true); });
                }
                g_state.repaint_requested = true;
            }
            if (g_state.podcast_search_dirty)
            {
                g_state.podcast_search_dirty = false;
                std::string query = g_state.queued_podcast_search;
                int expect_id = g_state.podcast_search_id;
                tasks::spawn([query, expect_id]() {
                    auto shows = fetch_podcast_search(query);
                    {
                        std::lock_guard<std::recursive_mutex> lock(g_state.podcast_mutex);
                        if (g_state.podcast_search_id != expect_id)
                            return;
                    }
                    std::atomic_store(&g_state.podcast_search_results,
                                      std::make_shared<const std::vector<PodcastShow>>(
                                          std::move(shows)));
                    {
                        std::lock_guard<std::recursive_mutex> lock(g_state.podcast_mutex);
                        g_state.podcast_search_loading = false;
                    }
                    g_state.repaint_requested = true;
                });
            }
            if (g_state.artist_search_dirty)
            {
                g_state.artist_search_dirty = false;
                std::string query = g_state.queued_artist_search;
                int expect_id = g_state.search_id;
                tasks::spawn("artist-search", [query, expect_id]() { artist_search_and_update(query, expect_id); });
            }

            // Lyrics: prefetch the current track's lyrics in the background
            // as soon as a track starts, so they are ready the moment the
            // lyrics panel is opened. Runs entirely off the audio path (disk
            // cache first, then a metadata-only backend call), so cached
            // tracks get lyrics too.
            // Chapter markers: YouTube chapters are fetched off-thread and
            // cached separately from mpv's chapter-list (direct stream URLs
            // don't carry the watch-page chapters).
            {
                static std::string s_chapters_for;
                if (!g_state.current_track_id.empty() &&
                    g_state.current_track_id != s_chapters_for)
                {
                    s_chapters_for = g_state.current_track_id;
                    const int seq = g_state.playback_chapters_seq.fetch_add(1) + 1;
                    if (g_state.current_track_id.size() == 11)
                    {
                        const std::string cid = g_state.current_track_id;
                        tasks::spawn("chapters", [cid, seq]() {
                            load_chapters_worker(cid, seq);
                        });
                    }
                    else
                    {
                        std::atomic_store(&g_state.playback_chapters,
                                          std::shared_ptr<const PlaybackChapters>());
                    }
                }
            }
            {
                bool want = g_state.lyrics_refresh_requested.exchange(false);
                if (g_state.lyrics_dirty)
                {
                    g_state.lyrics_dirty = false;
                    want = true;
                }
                // One fetch per track: track starts, panel opens and crossfade
                // midpoints can all queue the same id in the same second; the
                // slow provider cascade must not be paid four times.
                static std::string s_lyrics_inflight;
                const bool same_inflight =
                    g_state.lyrics_loading && s_lyrics_inflight == g_state.lyrics_requested_id;
                if (want && !g_state.lyrics_requested_id.empty())
                {
                    auto snap = std::atomic_load(&g_state.lyrics);
                    bool have = snap && snap->track_id == g_state.lyrics_requested_id && snap->lyrics.ok;
                    if (!have && !same_inflight)
                    {
                        g_state.lyrics_seq++;
                        g_state.lyrics_loading = true;
                        const std::string lyrics_id = g_state.lyrics_requested_id;
                        s_lyrics_inflight = lyrics_id;
                        const int lyrics_seq = (int)g_state.lyrics_seq;
                        tasks::spawn("lyrics", [lyrics_id, lyrics_seq]() {
                            load_lyrics_worker(lyrics_id, lyrics_seq);
                        });
                    }
                }
                // Warm the next few queue rows while the current song plays,
                // so the immersive transition does not wait for a provider.
                static std::string s_prefetch_for;
                if (!g_state.current_track_id.empty() &&
                    g_state.current_track_id != s_prefetch_for)
                {
                    s_prefetch_for = g_state.current_track_id;
                    std::vector<std::string> upcoming;
                    for (const Track &t : g_state.play_queue)
                    {
                        if (t.id.empty() || t.id == g_state.current_track_id)
                            continue;
                        upcoming.push_back(t.id);
                        if (upcoming.size() >= 3)
                            break;
                    }
                    if (!upcoming.empty())
                        tasks::spawn("lyrics-prefetch",
                                     [upcoming]() { prefetch_lyrics(upcoming); });
                }
            }

            // Studio: the in-Studio YouTube beat search has its own query and
            // snapshot so it can never disturb the Home/search tab.
            if (g_state.studio_search_dirty)
            {
                g_state.studio_search_dirty = false;
                std::string query = g_state.studio_queued_search;
                int expect = g_state.studio_search_seq.load();
                g_state.studio_search_loading = true;
                {
                    std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                    g_state.studio_search_error.clear();
                }
                tasks::spawn("studio-search", [query, expect]() {
                    bool failed = false;
                    std::vector<Track> results = fetch_search(query, &failed);
                    if (g_state.studio_search_seq.load() != expect)
                        return;
                    if (failed)
                    {
                        BackendError err = take_backend_error();
                        std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                        g_state.studio_search_error =
                            err.ok() ? backend_error_user_message(err)
                                     : "Could not search YouTube Music.";
                    }
                    std::atomic_store(
                        &g_state.studio_search_results,
                        std::make_shared<const std::vector<Track>>(std::move(results)));
                    g_state.studio_search_loading = false;
                    g_state.repaint_requested = true;
                });
            }

            // Studio: waveform + beat analysis for the selected beat. A YouTube
            // beat is downloaded first (analysis needs a local file); local
            // tracks are already on disk.
            if (g_state.studio_analysis_dirty)
            {
                g_state.studio_analysis_dirty = false;
                if (!g_state.studio_analysis_requested_id.empty())
                {
                    const std::string beat_id = g_state.studio_analysis_requested_id;
                    const std::string cache = studio_analysis_cache_path(beat_id);
                    const int seq = g_state.studio_analysis_seq.fetch_add(1) + 1;
                    const Track beat = g_state.studio_beat;
                    g_state.studio_analyzing = true;
                    {
                        std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                        g_state.studio_analysis_error.clear();
                    }
                    tasks::spawn("studio-analyze", [beat_id, cache, seq, beat]() {
                        std::string audio;
                        if (is_local_track_id(beat_id))
                            audio = beat.url;
                        else
                        {
                            audio = find_cached_audio_path(beat_id);
                            if (audio.empty())
                                audio = get_cached_audio_path(beat_id);
                        }
                        StudioAnalysis analysis;
                        const bool ok = !audio.empty() &&
                                        fetch_studio_analysis(beat_id, audio, cache, analysis);
                        if (g_state.studio_analysis_seq.load() != seq)
                            return; // a newer beat superseded this one
                        if (ok)
                        {
                            std::atomic_store(
                                &g_state.studio_analysis,
                                std::make_shared<const StudioAnalysis>(std::move(analysis)));
                            std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                            g_state.studio_analysis_error.clear();
                        }
                        else
                        {
                            BackendError err = take_backend_error();
                            std::lock_guard<std::mutex> lock(g_state.fetch_error_mutex);
                            g_state.studio_analysis_error =
                                err.ok() ? backend_error_user_message(err)
                                         : "Could not analyse this beat.";
                        }
                        g_state.studio_analyzing = false;
                        g_state.repaint_requested = true;
                    });
                }
            }

            // Sleep timer: ramp the volume down over the final 5 s, then
            // pause and restore the user's level.
            if (g_state.sleep_armed)
            {
                auto remain = std::chrono::duration_cast<std::chrono::seconds>(
                                  g_state.sleep_deadline - now)
                                  .count();
                if (remain <= 0)
                {
                    g_state.sleep_armed = false;
                    g_state.sleep_fade_started = false;
                    if (g_state.sleep_volume_restore >= 0)
                        g_player->set_volume(g_state.sleep_volume_restore);
                    g_state.sleep_volume_restore = -1;
                    g_state.user_pause_requested = true;
                    ui_notify(UiNotifyType::Info, "Sleep timer",
                              "Paused — good night.");
                }
                else if (remain <= (double)tunable("playback.sleep_fade_sec") && g_state.playing)
                {
                    if (!g_state.sleep_fade_started)
                    {
                        g_state.sleep_volume_restore =
                            (int)g_player->get_property_double("volume");
                        g_state.sleep_fade_started = true;
                    }
                    float base = (float)g_state.sleep_volume_restore;
                    g_player->set_volume((int)(base * (float)remain / tunable("playback.sleep_fade_sec")));
                    g_state.repaint_requested = true;
                }
            }

            // Play/Pause (explicit state, never a blind toggle)
            if (g_state.user_play_requested)
            {
                DLOG("USER play (pending=%d)", (int)g_state.session_restore_pending);
                automix_reset_for_interruption();
                g_player->set_paused(false);
                g_state.playing = true;
                g_state.user_play_requested = false;
                mpris->update_playback_status(true);
                update_discord_presence();
            }
            if (g_state.user_pause_requested)
            {
                DLOG("USER pause");
                automix_reset_for_interruption();
                g_player->set_paused(true);
                g_state.playing = false;
                g_state.user_pause_requested = false;
                mpris->update_playback_status(false);
                update_discord_presence();
            }

            // Save session periodically. Each file is written only when its
            // content actually changed -- an idle app used to rewrite five
            // files every 10 s for no reason (disk wakeups + wear).
            if (std::chrono::duration_cast<std::chrono::seconds>(now - last_save_time).count() >= 10)
            {
                // Pick up Settings changed while running (Discord id, write-back).
                writeback_set_enabled(g_state.settings.server_sync && !backend_is_guest());
                discord_apply_client_id();

                // Signing in (in-app helper, crossfade-login command or another
                // process) replaces the auth file while the app is running.
                // Restart the backend so the new session is used without a
                // relaunch.
                {
                    std::error_code mtime_ec;
                    const auto mtime =
                        std::filesystem::last_write_time(backend_auth_file_path(), mtime_ec);
                    if (!mtime_ec &&
                        (!last_auth_mtime_known || mtime != last_auth_mtime))
                    {
                        DLOG("auth file changed; restarting backend");
                        g_state.auth_refresh_requested = true;
                        last_auth_mtime = mtime;
                        last_auth_mtime_known = true;
                    }
                }

                // Periodic cover sweep: heals downloads whose cover fetch
                // failed transiently at some point (backlogged ones heal on
                // the first pass; the timer starts already due for that).
                static auto last_cover_sweep = now - std::chrono::minutes(15);
                if (std::chrono::duration_cast<std::chrono::minutes>(now - last_cover_sweep).count() >= 15)
                {
                    last_cover_sweep = now;
                    maybe_sweep_missing_covers();
                }

                MpvPlayer *dp = display_player();
                const double pos = dp ? dp->get_property_double("time-pos") : 0.0;
                const int vol = (g_cf.pending || g_cf.active)
                                    ? (int)g_cf.user_volume
                                    : (int)g_player->get_property_double("volume");
                std::string sess_sig = g_state.current_track_id + '|' +
                                       g_state.current_title + '|' +
                                       g_state.current_artist + '|' +
                                       std::to_string((int)pos) + '|' +
                                       std::to_string(vol) + '|' +
                                       (g_state.playing ? "p" : "s") + '|' +
                                       std::to_string((int)g_state.current_playlist_source.load()) + '|' +
                                       std::to_string(g_state.current_track_index) + '|' +
                                       g_state.search_buffer + '|' +
                                       g_state.current_thumbnail_url + '|' +
                                       g_state.current_album_id + '|' +
                                       g_state.current_artist_id + '|' +
                                       g_state.album_browse_id + '|' +
                                       g_state.album_title + '|' +
                                       g_state.album_artist + '|' +
                                       g_state.artist_browse_id + '|' +
                                       g_state.artist_name;
                static std::string s_last_sess_sig;
                static int s_last_vol = -1;
                if (sess_sig != s_last_sess_sig || s_last_vol != vol)
                {
                    save_session(g_state, *display_player(),
                                 (g_cf.pending || g_cf.active)
                                     ? (int)g_cf.user_volume
                                     : -1);
                    s_last_sess_sig = sess_sig;
                    s_last_vol = vol;
                }

                // Settings: the notes box only saves on blur, and a blur that
                // happens while the panel is being swapped out (tab click)
                // would otherwise wait for the next pass -- so still compare
                // and flush on any real change.
                static Settings s_last_saved;
                static bool s_settings_saved = false;
                if (!s_settings_saved || !(g_state.settings == s_last_saved))
                {
                    save_settings(g_state.settings);
                    s_last_saved = g_state.settings;
                    s_settings_saved = true;
                }

                if (g_history_dirty.exchange(false))
                    save_playback_history(g_state.playback_history);
                if (g_counts_dirty.exchange(false))
                {
                    save_play_counts(g_state.play_counts);
                    save_play_log(g_state.play_log);
                }
                if (g_state.queue_dirty.exchange(false))
                    save_play_queue(g_state.play_queue);
                last_save_time = now;
            }

            // Party: drain guest add/undo requests here, on the main thread.
            // HTTP workers only ever enqueue immutable requests; this call is
            // the single place where guest songs enter state.play_queue.
            if (party_running())
            {
                const double party_pos = g_player->cached_time_pos();
                const double party_dur = g_player->cached_duration();
                party_tick(g_state, party_pos, party_dur, !g_state.playing.load());
            }

            // Room correction: plays the calibration sweep, collects the
            // recording and runs the filter design. Cheap no-op when idle.
            roomeq::tick(g_state, *g_player);

            // ---- Rendering decision ----
            // Housekeeping above runs on its own cadence; the full ImGui
            // layout + GL swap only happens when something is actually
            // visible to render: an input event, animation, a requested
            // repaint, loading feedback, the moving seek bar while playing,
            // or a 5 s safety frame that catches any unflagged state drift.
            // A minimized/hidden window never renders at all.
            static auto last_render_time = std::chrono::steady_clock::now();
            const bool want_render =
                (have_event || repaint_now || animating || g_state.loading ||
                 recently_active || g_cf.pending.load() ||
                 g_cf.active.load() || (g_state.playing) || g_state.video_active ||
                 g_state.video_loading.load() || g_state.video_page_alpha > 0.001f ||
                 (now - last_render_time) > std::chrono::seconds(tunable_int("ui.render_safety_sec"))) &&
                !g_window_hidden;
            if (want_render)
            {
            // Re-scale the ImGui style only when something that feeds it
            // changed. Re-running ScaleAllSizes() and the full palette
            // assignment on every frame was pure per-frame CPU work.
            static Settings s_last_applied_settings;
            static bool s_settings_applied = false;
            static bool s_applied_low_power = low_power;
            if (!s_settings_applied ||
                !(g_state.settings == s_last_applied_settings) ||
                low_power != s_applied_low_power ||
                ui_theme_animating())
            {
                set_lyrics_translation_language(
                    g_state.settings.lyrics_translation_language);
                apply_ui_scale(g_state.settings);
                s_last_applied_settings = g_state.settings;
                s_settings_applied = true;
                s_applied_low_power = low_power;
            }
            // Worker-set status flips are applied on the UI thread (status_text
            // is a UI-thread string; see AppState::status_ready_pending).
            if (g_state.status_ready_pending.exchange(false))
                g_state.status_text = "Ready.";
#ifdef P100_WINDOWS
            // Repaint the native frame when the light/dark theme settles.
            static bool chrome_light = ui_theme_is_light();
            if (chrome_light != ui_theme_is_light())
            {
                chrome_light = ui_theme_is_light();
                apply_window_chrome(window);
            }
#endif

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            smooth_scroll_begin_frame(); // capture & zero io.MouseWheel BEFORE NewFrame consumes it
            ui_popup_blur_reset();       // popups re-register while this frame is built
            ImGui::NewFrame();           // now sees io.MouseWheel == 0 → no default scroll
            ui_kbd::frame_begin(g_state);

            const bool fullscreen_view = ui_is_fullscreen(g_state);
            ui_anim_sidebar_freeze(fullscreen_view);
            static bool s_was_fullscreen_view = false;
            if (fullscreen_view && !s_was_fullscreen_view)
            {
                // Entering a takeover: release any focused shell field, clear
                // the deferred search dropdown and close open context menus so
                // nothing can linger above the fullscreen surface.
                ImGui::ClearActiveID();
                ui_close_search_overlay(g_state);
                ui_kbd::cancel_hints();
                ImGui::ClosePopupsExceptModals();
            }
            s_was_fullscreen_view = fullscreen_view;

            process_texture_queue();
            playlist_export_poll(g_state);

            // Mirror crossfade state for the backdrop transition. The colour
            // wash eases over the same window as the audio blend.
            g_state.crossfade_active = g_cf.pending.load() || g_cf.active.load();
            g_state.crossfade_seconds = (float)g_cf.seconds;
            g_state.automix_active = g_state.crossfade_active && g_cf.automix_active;
            g_state.automix_next_title =
                g_state.automix_active ? g_cf.automix_next_title : std::string();
            if (g_state.crossfade_active)
            {
                const double elapsed = std::chrono::duration<double>(now - g_cf.start).count();
                g_state.crossfade_progress =
                    (float)std::clamp(elapsed / std::max(g_cf.seconds, 0.1), 0.0, 1.0);
                g_state.crossfade_user_volume = (int)std::lround(g_cf.user_volume);
                if (g_fade_player)
                {
                    g_state.crossfade_position =
                        std::max(0.0, g_fade_player->cached_time_pos());
                    g_state.crossfade_duration =
                        std::max(0.0, g_fade_player->cached_duration());
                }
                if (g_state.crossfade_duration <= 0.0 && g_cf.track.duration_sec > 0)
                    g_state.crossfade_duration = (double)g_cf.track.duration_sec;

                // Lyrics switch at the same midpoint as the bottom bar.
                if (g_state.crossfade_progress >= 0.5f &&
                    g_state.lyrics_requested_id != g_state.current_track_id)
                {
                    g_state.lyrics_requested_id = g_state.current_track_id;
                    g_state.lyrics_dirty = true;
                    g_state.lyrics_loading = true;
                }
            }
            else
            {
                g_state.crossfade_progress = 0.0f;
                g_state.crossfade_position = 0.0;
                g_state.crossfade_duration = 0.0;
            }

            ui_backdrop_update(g_state);
            apply_cover_accent(g_state);
            ui_backdrop_draw();

            if (fullscreen_view)
            {
                // Fullscreen video / lyrics owns the whole viewport. Keep the
                // entire normal shell off the draw list and out of the input
                // path so no sidebar, header, tab strip or bottom bar can bleed
                // through or capture hidden clicks.
                g_state.search_editing = false;
                g_state.focus_search_requested = false;
                resolve_current_track_links(g_state);
                ui_history_sync_active(g_state);
                ui_nav_scroll_capture(false);
                if (g_state.video_active && g_state.video_theater)
                    draw_video_fullscreen(g_state, *g_player);
            }
            else
            {
                ui_kbd::scope_begin("sidebar");
                draw_sidebar(g_state);
                ui_kbd::scope_end();
                ui_kbd::scope_begin("header");
                draw_content_header(g_state);
                ui_kbd::scope_end();
                ui_kbd::scope_begin("content");
                draw_main_ui(g_state, *g_player);
                ui_kbd::scope_end();
                ui_kbd::scope_begin("bottom");
                draw_bottom_bar(g_state, *g_player);
                ui_kbd::scope_end();
                draw_party_chip(g_state);
                // Top-most interactive surface of the frame (must be submitted
                // after the other windows): the search typeahead dropdown.
                draw_search_suggestions_overlay(g_state);
            }
            updater::poll();
            autosync::poll(g_state);
            draw_playlist_export_popup(g_state);
            draw_playlist_export_progress(g_state);
            ui_auth_poll(g_state);
            // Toasts normally sit above everything, but they would break the
            // immersive lyrics takeover (their windows are pulled to the front
            // of the display list). Skip drawing them while it is up; anything
            // that arrived meanwhile simply expires or is shown after exit.
            if (!g_state.lyrics_immersive)
                ui_notify_draw();
            // Draw the QR takeover after the toasts so it is a true top-most
            // surface. The modal already blocks clicks to everything behind it.
            draw_party_fullscreen(g_state);
            draw_lyrics_immersive(g_state, *g_player);
            draw_song_about(g_state);
            ui_kbd::draw_palette(g_state);
            if (!fullscreen_view)
                ui_kbd::draw_overlay();

            if (show_demo)
            {
                ImGui::Begin("Unicode Test", &show_demo);
                ImGui::Text("English: Hello World");
                ImGui::Text("Cyrillic: Привет, мир!");
                ImGui::Text("Romanian: Bună ziua, lume!");
                ImGui::Text("Romanian diacritics: ă â î ș ț");
                ImGui::End();
            }

            if (g_state.show_shortcuts)
            {
                ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                                        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                ImGui::SetNextWindowSize(ImVec2(430.0f * ui_m().layout_scale, 0.0f), ImGuiCond_Always);
                ImGui::Begin("Keyboard shortcuts", &g_state.show_shortcuts,
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoSavedSettings);
                const char *group = nullptr;
                for (const ShortcutDef &d : shortcut_defs())
                {
                    if (!group || strcmp(group, d.group) != 0)
                    {
                        group = d.group;
                        ImGui::Spacing();
                        ImGui::TextColored(ui_c().text_muted, "%s", d.group);
                    }
                    ImGui::Text("%-16s %s", shortcut_label(d.id).c_str(), d.label);
                }
                ImGui::Spacing();
                ImGui::TextColored(ui_c().text_muted, "Vim navigation (enable in Settings -> Shortcuts)");
                ImGui::Text("j / k            Next / previous item");
                ImGui::Text("h / l            Left / right (l opens lyrics on a list)");
                ImGui::Text("Enter            Play / open the focused item");
                ImGui::Text("gg / G           First / last");
                ImGui::Text("Ctrl+d / Ctrl+u  Half page down / up");
                ImGui::Text("Tab / Shift+Tab  Sidebar / content / bottom bar");
                ImGui::Text("Ctrl+1..9        Jump to a sidebar tab");
                ImGui::Text("f                Hints (type the label over a control)");
                ImGui::Text(":                Command palette");
                ImGui::Text("Shift+V          Visual selection (j/k, Esc)");
                ImGui::Text("Shift+J / K      Move a queue/playlist row");
                ImGui::Text("h / l            Adjust a focused slider");
                ImGui::Spacing();
                ImGui::TextColored(ui_c().text_muted, "Studio (in the Studio tab)");
                ImGui::Text("C                Add cue at playhead");
                ImGui::Text("[ / ]            Set loop in / out");
                ImGui::Text("F                Follow the playhead");
                ImGui::Text("Ctrl+Z           Undo songwriting edit");
                ImGui::Spacing();
                ImGui::TextDisabled("Rebind any of these in Settings -> Shortcuts.");
                ImGui::End();
            }

            draw_backend_debug(g_state);
            draw_native_backend_window(g_state);
            draw_automix_inspector(g_state);
            draw_autosync_inspector(g_state);

            // Video: the page computed the on-screen size while building the
            // UI; decode/upload the next frame now, before the ImGui draw
            // list samples the texture. While a preload runs off-screen, a
            // small preview frame is enough to know the stream has video.
            if (g_state.video_active || g_state.video_loading.load() ||
                g_state.video_page_alpha > 0.001f)
            {
                if (g_state.video_loading.load())
                {
                    video_preload_poll();
                    if (!g_state.video_active)
                    {
                        int tw = 0, th = 0;
                        video_render_target_size(video_surface().aspect(), tw, th);
                        video_surface().set_target_size(tw, th);
                    }
                    video_surface().render();
                    video_preload_tick(video_surface().has_frame());
                }
                else
                {
                    video_surface().render();
                }
            }

            ui_kbd::frame_end(g_state);
            ImGui::Render();
            glViewport(0, 0, (int)io.DisplaySize.x, (int)io.DisplaySize.y);
            glClearColor(ui_c().bg.x, ui_c().bg.y, ui_c().bg.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ui_hero_blur_process();
            ui_backdrop_render_shader();
            ImDrawData *draw_data = ImGui::GetDrawData();
            const int glass_count = ui_popup_blur_count();
            if (glass_count > 0)
            {
                // Popups that asked for frosted glass need the framebuffer
                // behind them blurred *this* frame. Render the command lists
                // in slices, and between the slice that ends at a popup and
                // that popup's own list, capture and blur its region.
                const ImVec2 fb_scale = draw_data->FramebufferScale;
                const int fb_w = (int)(draw_data->DisplaySize.x * fb_scale.x);
                const int fb_h = (int)(draw_data->DisplaySize.y * fb_scale.y);

                auto render_range = [&](int from, int to) {
                    if (to <= from)
                        return;
                    ImDrawData slice = *draw_data;
                    slice.CmdLists.clear();
                    for (int i = from; i < to; ++i)
                        slice.CmdLists.push_back(draw_data->CmdLists[i]);
                    slice.CmdListsCount = to - from;
                    ImGui_ImplOpenGL3_RenderDrawData(&slice);
                };

                struct GlassEntry
                {
                    int cmd_index = -1;
                    int slot = -1;
                };
                std::vector<GlassEntry> entries;
                for (int i = 0; i < glass_count; ++i)
                {
                    const int index = ui_popup_blur_index(i, draw_data);
                    if (index >= 0)
                        entries.push_back({index, i});
                }
                std::sort(entries.begin(), entries.end(),
                          [](const GlassEntry &a, const GlassEntry &b) {
                              return a.cmd_index < b.cmd_index;
                          });
                int drawn = 0;
                for (const GlassEntry &entry : entries)
                {
                    if (entry.cmd_index < drawn)
                        continue;
                    render_range(drawn, entry.cmd_index);
                    ui_popup_blur_apply(entry.slot, draw_data->DisplayPos,
                                        fb_scale, fb_w, fb_h);
                    drawn = entry.cmd_index;
                }
                render_range(drawn, draw_data->CmdListsCount);
            }
            else
            {
                ImGui_ImplOpenGL3_RenderDrawData(draw_data);
            }
            SDL_GL_SwapWindow(window);
            if (!first_frame_done)
            {
                first_frame_done = true;
                diagnostics::mark("first-frame");
                DLOG("boot: first frame at %lld", DNOW());
            }
            last_render_time = std::chrono::steady_clock::now();
            }

            // Don't spin: schedule the next frame at a whole interval out --
            // but anchor the deadline to the START of this frame, not to the
            // moment the GL swap returned. With vsync on, SDL_GL_SwapWindow()
            // already parks the thread until the next vblank (~16.7 ms on a
            // 60 Hz display). Timing the interval from after the swap stacked
            // a full 16 ms sleep on top of that block: a 33 ms cycle, i.e. a
            // hard ~30 FPS cap (and worse once a frame takes >1 ms to build).
            // Mesa/compositing WMs on Linux return from the swap immediately,
            // which is why the old code looked fine there and only Windows
            // (WGL honours swap interval 1) appeared to drop frames.
            next_frame = now + std::chrono::milliseconds(interval_ms);
        }
    }

    diagnostics::stop_watchdog();
    DLOG("shutdown: save session");
    // ---- Save session on shutdown ----
    save_session(g_state, *g_player,
                 (g_cf.pending || g_cf.active) ? (int)g_cf.user_volume : -1);
    save_settings(g_state.settings); // catch edits made after the last widget blur
    save_playback_history(g_state.playback_history);
    save_play_counts(g_state.play_counts);
    save_play_log(g_state.play_log);
    save_play_queue(g_state.play_queue);
    if (g_state.studio_project_loaded && g_state.studio_project_dirty)
        save_song_project(g_state.studio_project);

    // Drop any half-recorded stream (it wasn't finished).
    discard_recording();

    // ---- Cleanup ----
    DLOG("shutdown: party stop");
    warm_start::stop_server();
    party_stop();
    roomeq::cancel(nullptr);
    DLOG("shutdown: backend stop");
    cancel_backend_startup();
    if (backend_boot_thread.joinable())
        backend_boot_thread.join();
    stop_backend();
    DLOG("shutdown: writeback");
    stop_writeback_worker();
    DLOG("shutdown: library");
    library::shutdown();
    // Stop the update checker from waking a dying loop or posting after SDL quits.
    updater::shutdown();
    DLOG("shutdown: tasks");
    tasks::shutdown();
    DLOG("shutdown: textures");
    clear_texture_cache();
    DLOG("shutdown: players");
    // The render context must go before the GL context and the mpv handles.
    video_surface().detach();
    g_player.reset();
    g_fade_player.reset();
    g_player_raw = nullptr;
    mpris.reset();
    DLOG("shutdown: imgui gl");
    ImGui_ImplOpenGL3_Shutdown();
    DLOG("shutdown: imgui sdl");
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    DLOG("shutdown: gl context");
    SDL_GL_DeleteContext(gl_context);
    DLOG("shutdown: window");
    SDL_DestroyWindow(window);
    DLOG("shutdown: sdl quit");
    SDL_Quit();
    DLOG("shutdown: notify");

#ifdef P100_WINDOWS
    win_notify::shutdown();
#else
    stop_notifications();
    if (notify_init_done)
        notify_uninit();
#endif
    data_transfer::mark_shutdown_ready();
    DLOG("shutdown: done");
    // Apply a staged self-update after every resource has been released and
    // exec the new build. No-op unless the user chose "Restart & update".
    updater::finalize_pending_update(argc, argv);
    // GLib/GDBus and SDL can leave atexit/static teardown waiting on helper
    // threads after main returns. Every resource we own has been released
    // above, so leave the process deterministically instead of hanging on a
    // library's static destructor.
    std::fflush(nullptr);
    std::_Exit(0);
}