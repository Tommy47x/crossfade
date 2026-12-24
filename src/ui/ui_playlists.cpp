#include "ui.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_theme.h"
#include "ui_notify.h"
#include "ytdlp.h"
#include "writeback.h"
#include "paths.h"
#include "persist_util.h"
#include "tasks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#ifdef P100_WINDOWS
#include "win_process.h"
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif

// ---- Playlist export (M3U / XSPF) ----
struct ExportPopupState
{
    int index = -1;
    bool xspf = false;
    char path[512] = "";
};
static ExportPopupState s_export;

// Deferred playlist-context actions. The same menu is opened from the
// Playlists tab and from the sidebar, and some actions must not run inside
// the list loop that opened the menu (deleting would invalidate the vector
// being iterated) or need the Playlists tab to be active (rename/export
// dialogs live there). Actions are recorded here and applied by
// ui_playlist_context_tick() and draw_playlists_panel().
static std::string g_pending_rename_name;
static std::string g_pending_export_name;
static bool g_pending_export_xspf = false;
static int g_pending_delete = -1;

static std::string expand_tilde(const std::string &p)
{
    if (p.rfind("~/", 0) == 0)
    {
#ifdef P100_WINDOWS
        const char *home = getenv("USERPROFILE");
#else
        const char *home = getenv("HOME");
#endif
        if (home && *home)
            return std::string(home) + p.substr(1);
    }
    return p;
}

static void export_playlist_file(const Playlist &pl, const std::string &path_raw, bool xspf)
{
    const std::string path = expand_tilde(path_raw);
    if (path.empty())
        return;
    std::ofstream out(path);
    if (!out.good())
    {
        ui_notify(UiNotifyType::Error, "Export failed",
                  "Could not write " + path);
        return;
    }
    out << (xspf ? playlist_xspf(pl) : playlist_m3u(pl));
    out.close();
    ui_notify(UiNotifyType::Success,
              xspf ? "Exported as XSPF" : "Exported as M3U",
              std::to_string(pl.tracks.size()) + " tracks → " + path);
}

static char s_spotify_url[512] = "";
static bool s_spotify_import_complete = false;
static std::vector<std::string> s_spotify_unmatched;

static void begin_spotify_import(AppState &state)
{
    if (state.spotify_import_running.load())
        return;
    const std::string link = s_spotify_url;
    if (link.empty())
        return;
    s_spotify_unmatched.clear();
    state.spotify_import_running = true;
    std::atomic_store(&state.spotify_import_result,
                      std::shared_ptr<const SpotifyImportResult>());
    AppState *sp = &state;
    tasks::spawn("spotify-import", [sp, link]() {
        auto result = fetch_spotify_import(link);
        std::atomic_store(&sp->spotify_import_result,
                          std::make_shared<const SpotifyImportResult>(std::move(result)));
        sp->spotify_import_running = false;
        sp->repaint_requested = true;
    });
}

static void finish_spotify_import(AppState &state)
{
    auto result = std::atomic_load(&state.spotify_import_result);
    if (!result)
        return;
    if (!result->error.empty())
        return;
    if (result->tracks.empty())
        return;
    std::string name = result->name.empty() ? "Spotify import" : result->name;
    auto names = get_playlist_names();
    std::string unique = name;
    int suffix = 2;
    while (std::find(names.begin(), names.end(), unique) != names.end())
        unique = name + " (" + std::to_string(suffix++) + ")";
    state.playlists.push_back(Playlist{unique, result->tracks});
    save_playlist(unique, result->tracks);
    wb_sync_playlist(unique, result->tracks);
    state.selected_playlist_index = (int)state.playlists.size() - 1;
    state.playlists_youtube_id.clear();
    state.current_playlist_source = PlaylistSource::PLAYLIST;
    ui_history_navigate_current(state);
    s_spotify_unmatched = result->unmatched;
    std::string detail =
        std::to_string(result->tracks.size()) + " of " +
        std::to_string(result->total > 0 ? result->total : (int)result->tracks.size()) +
        " tracks added as \"" + unique + "\".";
    if (!result->unmatched.empty())
        detail += "\n" + std::to_string(result->unmatched.size()) +
                  " track(s) had no confident match and were left out.";
    ui_notify(UiNotifyType::Success, "Spotify playlist imported", detail, 7.0f);
    std::atomic_store(&state.spotify_import_result,
                      std::shared_ptr<const SpotifyImportResult>());
}

static void finish_spotify_login(AppState &state, int rc)
{
    state.spotify_login_running = false;
    if (rc == 0)
    {
        state.spotify_library_loaded = false;
        state.spotify_open_import_requested = true;
        ui_notify(UiNotifyType::Success, "Spotify connected",
                  "Your playlists are ready to import.", 5.0f);
    }
    else
    {
        const std::string detail =
            rc == 3 ? "No sign-in window could open (pywebview is "
                      "not installed). Paste a playlist link instead."
                    : "The Spotify window was closed before sign-in finished.";
        ui_notify(UiNotifyType::Error, "Spotify sign-in failed", detail, 7.0f);
    }
    state.repaint_requested = true;
}

static void start_spotify_login(AppState &state)
{
    if (state.spotify_login_running.exchange(true))
        return;
    const std::string script = p100_share_dir() + "/scripts/crossfade-login-helper.py";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(script, ec))
    {
        state.spotify_login_running = false;
        ui_notify(UiNotifyType::Error, "Sign-in helper missing",
                  "The Spotify sign-in helper was not found next to the app "
                  "files.", 8.0f);
        return;
    }
    AppState *sp = &state;
    const std::string result = p100_config_path("spotify-login-result.txt");
    std::filesystem::remove(result, ec);

#ifdef P100_WINDOWS
    // Same detached spawn as the YouTube browser sign-in, but with the child's
    // first window allowed to show: STARTF_USESHOWWINDOW/SW_HIDE made
    // pywebview open the Spotify window invisible. The old `cmd /c "<python>"
    // "<script>" --spotify` line also lost its quoting around paths with
    // spaces, so the helper never started at all.
    if (!winproc::spawn_argv_hidden({backend_python_path(), script, "--spotify",
                                     "--result-file", result}, false))
    {
        state.spotify_login_running = false;
        ui_notify(UiNotifyType::Error, "Could not start Spotify sign-in",
                  "The sign-in helper could not be launched.", 7.0f);
        return;
    }
    tasks::spawn("spotify-login", [sp, result]() {
        int rc = -1;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::minutes(15);
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::ifstream in(result);
            if (in)
            {
                std::string text;
                std::getline(in, text);
                try
                {
                    rc = std::stoi(text);
                }
                catch (...)
                {
                    rc = -1;
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        std::error_code rm_ec;
        std::filesystem::remove(result, rm_ec);
        finish_spotify_login(*sp, rc);
    });
#else
    tasks::spawn([sp, script]() {
        int rc = -1;
        const pid_t pid = fork();
        if (pid == 0)
        {
            const char *argv[] = {"python3", script.c_str(), "--spotify", nullptr};
            execvp("python3", const_cast<char *const *>(argv));
            _exit(127);
        }
        else if (pid > 0)
        {
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        finish_spotify_login(*sp, rc);
    });
#endif
}

struct SpotifyProgress
{
    int done = 0;
    int total = 0;
    std::string phase;
    std::string name;
};

static SpotifyProgress read_spotify_progress()
{
    SpotifyProgress out;
    std::ifstream in(p100_config_path("spotify_import_progress.json"));
    if (!in)
        return out;
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    out.done = persist::extract_int_field(json, "done");
    out.total = persist::extract_int_field(json, "total");
    out.phase = persist::extract_str_field(json, "phase");
    out.name = persist::extract_str_field(json, "name");
    return out;
}

static void refresh_spotify_library(AppState &state)
{
    if (state.spotify_library_running.exchange(true))
        return;
    state.spotify_library_loaded = false;
    AppState *sp = &state;
    tasks::spawn("spotify", [sp]() {
        std::string error;
        auto list = fetch_spotify_library(error);
        std::atomic_store(&sp->spotify_playlists,
                          std::make_shared<const std::vector<SpotifyPlaylistSummary>>(
                              std::move(list)));
        std::atomic_store(&sp->spotify_library_error,
                          std::make_shared<const std::string>(std::move(error)));
        sp->spotify_library_loaded = true;
        sp->spotify_library_running = false;
        sp->repaint_requested = true;
    });
}

static void import_spotify_source(AppState &state, const std::string &source)
{
    if (state.spotify_import_running.load() || source.empty())
        return;
    std::snprintf(s_spotify_url, sizeof(s_spotify_url), "%s", source.c_str());
    begin_spotify_import(state);
}

static void spotify_library_row(AppState &state, const SpotifyPlaylistSummary &entry,
                                float width)
{
    const UiMetrics &m = ui_m();
    ImGui::PushID(entry.id.c_str());
    const float row_h = 54.0f * m.layout_scale;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##spotify_row", ImVec2(width, row_h));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked())
    {
        const std::string source =
            entry.kind == "liked" ? std::string("liked")
                                  : "https://open.spotify.com/playlist/" + entry.id;
        import_spotify_source(state, source);
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hovered)
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + row_h),
                          ui_overlay_u32(0.055f), m.radius_md);
    const float art = 38.0f * m.layout_scale;
    const ImVec2 a0(pos.x + m.space_1, pos.y + (row_h - art) * 0.5f);
    ui_draw_cover(dl, entry.art, a0, ImVec2(a0.x + art, a0.y + art), m.radius_sm,
                  1.0f, entry.kind == "liked" ? UiIcon::Heart : UiIcon::Playlist,
                  "spotify_library", false, true);
    const float tx = a0.x + art + m.space_3;
    dl->AddText(g_ui_fonts.medium, 17.0f * m.text_scale,
                ImVec2(tx, pos.y + 8.0f * m.layout_scale), ui_text_u32(),
                ui_ellipsize(g_ui_fonts.medium, 17.0f, entry.name,
                             std::max(80.0f, width - art - 110.0f * m.layout_scale))
                    .c_str());
    std::string meta = entry.kind == "liked"
                           ? std::to_string(entry.count) + " liked songs"
                           : (entry.owner.empty() ? "Spotify playlist" : entry.owner);
    dl->AddText(g_ui_fonts.body, 14.0f * m.text_scale,
                ImVec2(tx, pos.y + 30.0f * m.layout_scale), ui_text_muted_u32(),
                ui_ellipsize(g_ui_fonts.body, 14.0f, meta,
                             std::max(80.0f, width - art - 110.0f * m.layout_scale))
                    .c_str());
    dl->AddText(g_ui_fonts.medium, 14.0f * m.text_scale,
                ImVec2(pos.x + width - 52.0f * m.layout_scale,
                       pos.y + (row_h - 14.0f * m.text_scale) * 0.5f),
                ui_accent_text_u32(), "Import");
    ImGui::PopID();
}

static void begin_export_popup(AppState &state, int index, bool xspf)
{
    if (index < 0 || index >= (int)state.playlists.size())
        return;
    s_export.index = index;
    s_export.xspf = xspf;
#ifdef P100_WINDOWS
    const char *home = getenv("USERPROFILE");
#else
    const char *home = getenv("HOME");
#endif
    const std::string def = std::string(home ? home : ".") + "/Downloads/" +
                            sanitize_filename(state.playlists[index].name) +
                            (xspf ? ".xspf" : ".m3u");
    std::snprintf(s_export.path, sizeof(s_export.path), "%s", def.c_str());
    ImGui::OpenPopup("Export playlist###ExportPlaylistPopup");
}

// Record an export request. The popup itself is opened later in the frame,
// at the same window/ID scope as its BeginPopupModal, so it also works when
// the menu was opened from the sidebar or from inside a child window.
static void open_export(AppState &state, int index, bool xspf)
{
    if (index < 0 || index >= (int)state.playlists.size())
        return;
    g_pending_export_name = state.playlists[index].name;
    g_pending_export_xspf = xspf;
}

static Playlist g_deleted_playlist;
static int g_deleted_playlist_index = -1;
static AppState *g_deleted_playlist_state = nullptr;

static void undo_delete_playlist()
{
    if (!g_deleted_playlist_state || g_deleted_playlist.name.empty())
        return;
    AppState &s = *g_deleted_playlist_state;
    const int at = std::max(0, std::min((int)s.playlists.size(), g_deleted_playlist_index));
    s.playlists.insert(s.playlists.begin() + at, g_deleted_playlist);
    save_playlist(g_deleted_playlist.name, g_deleted_playlist.tracks);
    s.selected_playlist_index = at;
    s.repaint_requested = true;
    g_deleted_playlist = Playlist{};
    g_deleted_playlist_index = -1;
    ui_notify(UiNotifyType::Info, "Playlist restored", "The playlist is back.", 4.0f);
}

static void delete_playlist_at(AppState &state, int index)
{
    if (index < 0 || index >= (int)state.playlists.size())
        return;
    g_deleted_playlist = state.playlists[index];
    g_deleted_playlist_index = index;
    g_deleted_playlist_state = &state;
    delete_playlist(state.playlists[index].name);
    wb_delete_playlist(state.playlists[index].name);
    state.playlists.erase(state.playlists.begin() + index);
    if (state.selected_playlist_index >= index)
    {
        if (state.selected_playlist_index == index)
            state.selected_playlist_index = -1;
        else
            state.selected_playlist_index--;
    }
    if (state.selected_playlist_index < 0)
        state.current_playlist_source = PlaylistSource::HOME;
    ui_notify(UiNotifyType::Info, "Playlist deleted",
              g_deleted_playlist.name + " was removed.", 6.0f, "Undo",
              &undo_delete_playlist);
}

static int find_playlist_by_name(const AppState &state, const std::string &name)
{
    for (int i = 0; i < (int)state.playlists.size(); ++i)
        if (state.playlists[i].name == name)
            return i;
    return -1;
}

// Shared playlist right-click menu (Playlists tab rows and sidebar rows).
// The caller opens `popup_id` inside the row's PushID scope, then calls this
// to render the menu. Destructive or tab-switching actions are only recorded
// here; ui_playlist_context_tick() and draw_playlists_panel() apply them once
// the list iteration is over.
void ui_playlist_context_menu(AppState &state, int index, const char *popup_id)
{
    if (index < 0 || index >= (int)state.playlists.size())
        return;
    const Playlist &pl = state.playlists[index];
    const UiMetrics &m = ui_m();
    static double s_ctx_start = -1.0;
    static uint64_t s_ctx_frame = 0;
    const uint64_t ctx_frame = ImGui::GetFrameCount();
    if (ctx_frame > s_ctx_frame + 1)
        s_ctx_start = -1.0;
    const bool pl_glass = ui_popup_glass_supported();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(m.space_4, m.space_3 + 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg,
                          pl_glass ? ImVec4(0, 0, 0, 0) : ui_popup_bg());
    ImGui::PushStyleColor(ImGuiCol_Border,
                          pl_glass ? ImVec4(0, 0, 0, 0) : ui_c().border_soft);
    ImGui::SetNextWindowSizeConstraints(ImVec2(230.0f * m.layout_scale, 0.0f),
                                        ImVec2(380.0f * m.layout_scale, FLT_MAX));
    if (ImGui::BeginPopup(popup_id))
    {
        s_ctx_frame = ctx_frame;
        if (ImGui::IsWindowAppearing())
        {
            s_ctx_start = ImGui::GetTime();
            if (ui_animations_enabled())
                ui_anim_request();
        }
        float ctx_a = 1.0f;
        float ctx_scale = 1.0f;
        if (ui_animations_enabled() && s_ctx_start >= 0.0)
        {
            const float t = (float)std::min(
                1.0, (ImGui::GetTime() - s_ctx_start) / ui_anim_duration(0.16));
            const float t2 = 1.0f - std::exp2(-10.0f * t); // expo-out
            ctx_a = t2;
            ctx_scale = 0.86f + 0.14f * t2;
            if (t < 1.0f)
                ui_anim_request();
        }
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ctx_a);
        ImDrawList *pdl = ImGui::GetWindowDrawList();
        if (pl_glass)
        {
            pdl->ChannelsSplit(2);
            pdl->ChannelsSetCurrent(1);
        }
        if (ui_menu_row("Rename", UiIcon::Pencil))
            g_pending_rename_name = pl.name;
        if (ui_menu_row("Duplicate playlist", UiIcon::Copy))
        {
            // Local-only copy: it gets its own name and is not linked to the
            // server counterpart until the user explicitly sends it.
            std::string name = pl.name + " copy";
            int n = 2;
            while (find_playlist_by_name(state, name) >= 0)
                name = pl.name + " copy " + std::to_string(n++);
            Playlist copy = pl;
            copy.name = name;
            state.playlists.push_back(copy);
            save_playlist(name, copy.tracks);
            ui_notify(UiNotifyType::Success, "Playlist duplicated", name, 4.0f);
            state.repaint_requested = true;
        }
        if (ui_menu_row("Send to YouTube Music", UiIcon::CloudUp))
            wb_push_playlist(pl.name, pl.tracks);
        if (ui_menu_row("Export as MP3", UiIcon::Download))
            open_playlist_mp3_export(state, pl.name, pl.tracks);
        if (ui_menu_row("Export as M3U", UiIcon::Download))
            open_export(state, index, false);
        if (ui_menu_row("Export as XSPF", UiIcon::Download))
            open_export(state, index, true);
        if (ui_menu_row("Delete playlist", UiIcon::Close, true))
            g_pending_delete = index;
        if (pl_glass)
        {
            pdl->ChannelsSetCurrent(0);
            const ImVec2 wp = ImGui::GetWindowPos();
            const ImVec2 ws = ImGui::GetWindowSize();
            const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
            const ImTextureID tex = ui_popup_blur_attach(pdl, wp, wmax);
            if (tex)
                ui_popup_glass_paint(pdl, tex, wp, wmax, m.radius_md, ctx_a);
            pdl->ChannelsMerge();
        }
        if (ctx_scale < 0.999f && pdl->VtxBuffer.Size > 0)
        {
            const ImVec2 anchor = ImGui::GetWindowPos();
            ImDrawVert *verts = pdl->VtxBuffer.Data;
            for (int v = 0; v < pdl->VtxBuffer.Size; ++v)
            {
                verts[v].pos.x = anchor.x + (verts[v].pos.x - anchor.x) * ctx_scale;
                verts[v].pos.y = anchor.y + (verts[v].pos.y - anchor.y) * ctx_scale;
            }
        }
        ImGui::PopStyleVar(); // ImGuiStyleVar_Alpha
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

// Apply context-menu actions that must run outside the list loop. Called once
// per frame from the main content window (see draw_main_ui).
void ui_playlist_context_tick(AppState &state)
{
    if (g_pending_delete >= 0)
    {
        const int index = g_pending_delete;
        g_pending_delete = -1;
        delete_playlist_at(state, index);
    }
    // Rename/export dialogs live in the Playlists panel; bring it up so the
    // pending request can be consumed there.
    if ((!g_pending_rename_name.empty() || !g_pending_export_name.empty()) &&
        state.current_tab != Tab::Playlists)
        ui_activate_tab(state, Tab::Playlists);
}

// ---------------------------------------------------------------------------
// Unified Playlists: YouTube playlists are pulled read-only into the same
// panel by default (settings.playlist_pull). Pushing stays opt-in per local
// playlist.
// ---------------------------------------------------------------------------

void ensure_youtube_playlists(AppState &state)
{
    if (backend_is_guest())
        return;
    std::lock_guard<std::recursive_mutex> lock(state.youtube_mutex);
    const bool pull = state.settings.playlist_pull;
    if (!state.youtube_playlists_loaded && !state.youtube_playlists_loading.load())
    {
        std::string raw;
        if (!cache_older_than_auth(youtube_playlists_cache_path()) &&
            read_text_file(youtube_playlists_cache_path(), raw) && !raw.empty())
        {
            auto cached = parse_youtube_playlists_response(raw);
            if (!cached.empty())
            {
                state.youtube_playlists = std::move(cached);
                state.youtube_playlists_loaded = true;
                state.youtube_playlists_refreshed = false;
            }
        }
        if (!state.youtube_playlists_loaded && pull)
        {
            state.youtube_playlists_loading = true;
            const uint64_t token =
                state.youtube_playlists_request.fetch_add(1, std::memory_order_relaxed) + 1;
            tasks::spawn("youtube", [&state, token]() {
                auto pls = fetch_youtube_playlists();
                BackendError err = take_backend_error();
                const bool got = !pls.empty();
                if (!got && err)
                    ui_notify_backend_error(err);
                std::lock_guard<std::recursive_mutex> lock(state.youtube_mutex);
                if (token != state.youtube_playlists_request.load(std::memory_order_relaxed))
                    return;
                if (got)
                    state.youtube_playlists = std::move(pls);
                state.youtube_playlists_loaded = true;
                state.youtube_playlists_loading = false;
                state.youtube_playlists_refreshed = got || !err;
                state.repaint_requested = true;
            });
        }
        return;
    }
    if (!pull)
        return;
    // A cached list is stale by definition: one silent refresh per session.
    if (state.youtube_playlists_loaded && !state.youtube_playlists_loading.load() &&
        !state.youtube_playlists_refreshed && state.youtube_playlists_retry_at == 0.0)
    {
        state.youtube_playlists_loading = true;
        const uint64_t token =
            state.youtube_playlists_request.fetch_add(1, std::memory_order_relaxed) + 1;
        tasks::spawn("youtube", [&state, token]() {
            auto pls = fetch_youtube_playlists();
            BackendError err = take_backend_error();
            const bool got = !pls.empty();
            std::lock_guard<std::recursive_mutex> lock(state.youtube_mutex);
            if (token != state.youtube_playlists_request.load(std::memory_order_relaxed))
                return;
            if (got)
            {
                state.youtube_playlists = std::move(pls);
                state.youtube_playlists_refreshed = true;
            }
            else
            {
                // Leave the cached rows alone and don't retry every frame.
                state.youtube_playlists_refreshed = true;
                state.youtube_playlists_retry_at = 0.0;
            }
            state.youtube_playlists_loading = false;
            state.repaint_requested = true;
        });
    }
}

static void ensure_youtube_playlist_tracks(AppState &state, const std::string &id)
{
    if (id.empty() || backend_is_guest())
        return;
    std::lock_guard<std::recursive_mutex> lock(state.youtube_mutex);
    if (state.youtube_playlist_loading_id == id)
        return;
    if (state.youtube_playlist_loaded_id != id)
    {
        std::string raw;
        const std::string cache_path = youtube_playlist_cache_path(id);
        if (!cache_older_than_auth(cache_path) &&
            read_text_file(cache_path, raw) && !raw.empty())
        {
            auto cached = parse_youtube_playlist_tracks_response(raw);
            if (!cached.empty())
            {
                std::atomic_store(&state.youtube_playlist_tracks,
                                  std::make_shared<const std::vector<Track>>(std::move(cached)));
                state.youtube_playlist_loaded_id = id;
                state.youtube_playlist_loaded_from_cache = true;
            }
        }
    }
    if (state.youtube_playlist_loaded_id != id &&
        state.youtube_playlist_failed_id != id)
    {
        state.youtube_playlist_loading_id = id;
        state.youtube_playlist_loading = true;
        const uint64_t token =
            state.youtube_playlist_request.fetch_add(1, std::memory_order_relaxed) + 1;
        tasks::spawn("youtube-playlist", [&state, id, token]() {
            auto tracks = fetch_youtube_playlist(id);
            BackendError err = take_backend_error();
            const bool got = !tracks.empty() || !err;
            {
                std::lock_guard<std::recursive_mutex> lock(state.youtube_mutex);
                if (token != state.youtube_playlist_request.load(std::memory_order_relaxed))
                    return;
                state.youtube_playlist_loading_id.clear();
                state.youtube_playlist_loading = false;
                if (got)
                {
                    std::atomic_store(
                        &state.youtube_playlist_tracks,
                        std::make_shared<const std::vector<Track>>(std::move(tracks)));
                    state.youtube_playlist_loaded_id = id;
                    state.youtube_playlist_failed_id.clear();
                    state.youtube_playlist_error_msg.clear();
                }
                else
                {
                    state.youtube_playlist_failed_id = id;
                    state.youtube_playlist_error_msg = backend_error_user_message(err);
                }
                state.repaint_requested = true;
            }
            if (!got)
                ui_notify_backend_error(err);
        });
    }
}

static void draw_playlists_youtube_contents(AppState &state)
{
    const UiMetrics &m = ui_m();
    const YouTubePlaylist *pl = nullptr;
    for (const auto &entry : state.youtube_playlists)
        if (entry.id == state.playlists_youtube_id)
        {
            pl = &entry;
            break;
        }
    if (!pl)
    {
        ui_empty_state(UiIcon::Playlist, "Playlist unavailable",
                       "Refresh the YouTube Music playlists above");
        return;
    }

    ensure_youtube_playlist_tracks(state, pl->id);
    auto tracks = std::atomic_load(&state.youtube_playlist_tracks);
    const bool current = state.youtube_playlist_loaded_id == pl->id;
    const bool loading = state.youtube_playlist_loading.load() &&
                         state.youtube_playlist_loading_id == pl->id;

    // Shared by the header pills and the row context menu so both entry
    // points queue the same work.
    auto download_all = [&]() {
        std::vector<Track> batch;
        for (const Track &t : *tracks)
            if (t.id.size() == 11 && find_cached_audio_path(t.id).empty())
                batch.push_back(t);
        state.download_batch = std::move(batch);
        state.download_batch_name = pl->title;
        ui_notify(UiNotifyType::Info, "Downloading playlist",
                  std::to_string(state.download_batch.size()) +
                      " tracks queued with lyrics and artwork.",
                  5.0f);
        state.repaint_requested = true;
    };
    auto export_mp3 = [&]() {
        open_playlist_mp3_export(
            state, pl->title.empty() ? "YouTube playlist" : pl->title, *tracks);
    };
    auto refresh_tracks = [&]() {
        state.youtube_playlist_loaded_id.clear();
        state.youtube_playlist_failed_id.clear();
        state.repaint_requested = true;
    };

    // Execute a deferred context-menu action once the contents are here.
    if (state.yt_action_id == pl->id)
    {
        if (current && tracks && !tracks->empty())
        {
            const int kind = state.yt_action_kind;
            state.yt_action_id.clear();
            state.yt_action_kind = 0;
            if (kind == 1)
                ui_play_track(state, tracks->front(), 0);
            else if (kind == 2)
                download_all();
            else if (kind == 3)
                export_mp3();
        }
        else if (!loading && state.youtube_playlist_failed_id == pl->id)
        {
            state.yt_action_id.clear();
            state.yt_action_kind = 0;
        }
    }

    std::string meta = std::to_string(pl->count > 0 ? pl->count : (tracks ? (int)tracks->size() : 0));
    meta += pl->count == 1 ? " track" : " tracks";
    ui_section_header(pl->title.empty() ? "YouTube playlist" : pl->title.c_str(),
                      meta.c_str());

    if (current && tracks && !tracks->empty())
    {
        // Same pill flow as the local playlist page: one row when it fits,
        // wrapped rows on narrow panes, compact labels under 620px.
        const float h = m.control_h;
        const float gap = m.space_2;
        const float avail = ImGui::GetContentRegionAvail().x;
        const bool compact = avail < 620.0f * m.layout_scale;
        const float play_w = (compact ? 78.0f : 112.0f) * m.layout_scale;
        const float download_w = (compact ? 112.0f : 158.0f) * m.layout_scale;
        const float export_w = (compact ? 82.0f : 132.0f) * m.layout_scale;
        const float refresh_w = (compact ? 88.0f : 126.0f) * m.layout_scale;
        const float total_w =
            play_w + download_w + export_w + refresh_w + gap * 3.0f;
        const ImVec2 row_pos = ImGui::GetCursorScreenPos();
        float x = row_pos.x;
        float y = row_pos.y;
        if (avail > total_w)
            x += (avail - total_w) * 0.5f;

        auto place = [&](const char *id, const char *label, UiIcon icon,
                         float width, bool primary, bool enabled,
                         bool *clicked) {
            const float w = std::min(width, avail);
            if (x > row_pos.x && x + w > row_pos.x + avail)
            {
                x = row_pos.x;
                y += h + gap;
            }
            *clicked = ui_pill_button(id, label, icon, ImVec2(x, y),
                                      ImVec2(w, h), primary, 1.0f, enabled);
            x += w + gap;
        };

        bool play_clicked = false, download_clicked = false;
        bool export_clicked = false, refresh_clicked = false;
        place("yt_pl_play_all", "Play all", UiIcon::Play, play_w, true, true,
              &play_clicked);
        place("yt_pl_download_all", compact ? "Download" : "Download all",
              UiIcon::Download, download_w, false, true, &download_clicked);
        place("yt_pl_export_mp3", compact ? "MP3" : "Export MP3",
              UiIcon::Download, export_w, false, true, &export_clicked);
        place("yt_pl_refresh", "Refresh", UiIcon::Refresh, refresh_w, false,
              !loading, &refresh_clicked);

        if (play_clicked)
            ui_play_track(state, tracks->front(), 0);
        if (download_clicked)
            download_all();
        if (export_clicked)
            export_mp3();
        if (refresh_clicked)
            refresh_tracks();

        ImGui::SetCursorScreenPos(ImVec2(row_pos.x, y + h));
        ImGui::Dummy(ImVec2(0.0f, m.space_2));

        const double reveal_start = ui_anim_track_list_reveal("playlist:yt", *tracks);
        const int count = (int)tracks->size();
        const float row_pitch = ui_track_row_pitch(ui_elem("list_thumb", 44.0f));
        ImGuiListClipper clipper;
        clipper.Begin(count, row_pitch);
        while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
            {
                const Track &track = (*tracks)[i];
                TrackRowOptions opt;
                opt.show_duration = true;
                opt.art_size = ui_elem("list_thumb", 44.0f);
                opt.reveal_start = reveal_start;
                opt.reveal_index = std::max(0, i - clipper.DisplayStart);
                ui_track_row(state, track, i, opt);
            }
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
        return;
    }

    if (loading)
    {
        ui_empty_state(UiIcon::Equalizer, "Loading playlist",
                       "Fetching tracks from YouTube Music");
        ui_anim_request();
        return;
    }
    if (!state.youtube_playlist_failed_id.empty() &&
        state.youtube_playlist_failed_id == pl->id)
    {
        if (ui_error_state(state.youtube_playlist_error_msg.empty()
                               ? "Couldn't load this playlist"
                               : state.youtube_playlist_error_msg.c_str()))
        {
            state.youtube_playlist_failed_id.clear();
            state.youtube_playlist_error_msg.clear();
            state.repaint_requested = true;
        }
        return;
    }
    ui_empty_state(UiIcon::Playlist, "Playlist is empty",
                   "This playlist has no tracks yet");
}

void ui_youtube_playlist_context_menu(AppState &state, const std::string &id,
                                      const char *popup_id)
{
    if (id.empty() || !popup_id)
        return;
    const UiMetrics &m = ui_m();
    const bool glass = ui_popup_glass_supported();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(m.space_4, m.space_3 + 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg,
                          glass ? ImVec4(0, 0, 0, 0) : ui_popup_bg());
    ImGui::PushStyleColor(ImGuiCol_Border,
                          glass ? ImVec4(0, 0, 0, 0) : ui_c().border_soft);
    ImGui::SetNextWindowSizeConstraints(ImVec2(240.0f * m.layout_scale, 0.0f),
                                        ImVec2(380.0f * m.layout_scale, FLT_MAX));
    if (ImGui::BeginPopup(popup_id))
    {
        ImDrawList *pdl = ImGui::GetWindowDrawList();
        if (glass)
        {
            pdl->ChannelsSplit(2);
            pdl->ChannelsSetCurrent(1);
        }
        const YouTubePlaylist *pl = nullptr;
        for (const auto &entry : state.youtube_playlists)
            if (entry.id == id)
            {
                pl = &entry;
                break;
            }
        const std::string title = pl ? pl->title : std::string();
        (void)title;
        auto select_it = [&]() {
            state.current_tab = Tab::Playlists;
            state.playlists_youtube_id = id;
            state.selected_playlist_index = -1;
            state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
            ensure_youtube_playlist_tracks(state, id);
            ui_history_navigate_current(state);
            state.repaint_requested = true;
        };
        auto request = [&](int kind) {
            select_it();
            state.yt_action_id = id;
            state.yt_action_kind = kind;
            ImGui::CloseCurrentPopup();
        };
        if (ui_menu_row("Play all", UiIcon::Play))
            request(1);
        if (ui_menu_row("Download all (audio + lyrics)", UiIcon::Download))
            request(2);
        if (ui_menu_row("Export as MP3", UiIcon::Download))
            request(3);
        if (ui_menu_row("Refresh from YouTube", UiIcon::Refresh))
        {
            state.youtube_playlist_loaded_id.clear();
            state.youtube_playlist_failed_id.clear();
            state.youtube_playlist_loading_id.clear();
            state.youtube_playlist_refreshed_id.clear();
            select_it();
            ImGui::CloseCurrentPopup();
        }
        (void)title;
        if (glass)
        {
            pdl->ChannelsSetCurrent(0);
            const ImVec2 wp = ImGui::GetWindowPos();
            const ImVec2 ws = ImGui::GetWindowSize();
            const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
            const ImTextureID tex = ui_popup_blur_attach(pdl, wp, wmax);
            if (tex)
                ui_popup_glass_paint(pdl, tex, wp, wmax, m.radius_md);
            pdl->ChannelsMerge();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void draw_playlists_panel(AppState &state)
{
    const UiMetrics &m = ui_m();
    ensure_youtube_playlists(state);
    static int rename_index = -1;
    static char rename_buf[128] = "";
    static char new_name[128] = "";
    bool open_rename = false;

    const float total_w = ImGui::GetContentRegionAvail().x;
    const float gap = m.space_4;
    float left_w = 245.0f * m.layout_scale;
    if (total_w < 600.0f * m.layout_scale)
        left_w = std::max(180.0f * m.layout_scale, total_w * 0.36f);
    left_w = std::min(left_w, total_w * 0.44f);

    ImGui::BeginChild("PlaylistList", ImVec2(left_w, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ui_scroll_top_begin();

    // Library entrance: the header leads, then the playlist rows cascade in
    // from the left. ui_anim_list_reveal restarts on a tab switch or when the
    // set of playlists changes, so adding one replays the stagger.
    const std::string first_pl =
        state.playlists.empty() ? std::string() : state.playlists.front().name;
    const std::string last_pl =
        state.playlists.empty() ? std::string() : state.playlists.back().name;
    const double list_start = ui_anim_list_reveal("playlist_library", 0,
                                                  state.playlists.size(), first_pl, last_pl);
    const UiEntrance head_in = ui_entrance(list_start, -1);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, head_in.alpha);

    ui_section_header("Your Library", nullptr);
    {
        const float field_pad_y =
            std::max(4.0f, (m.control_h - ImGui::GetTextLineHeight()) * 0.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(m.space_3, field_pad_y));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radius_sm);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_overlay_vec4(0.045f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_overlay_vec4(0.075f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_overlay_vec4(0.10f));
        ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
        ImGui::SetNextItemWidth(left_w - m.control_h - m.space_2);
        if (ImGui::InputTextWithHint("##newplaylist", "New playlist", new_name, sizeof(new_name),
                                     ImGuiInputTextFlags_EnterReturnsTrue))
        {
            std::string name = new_name;
            auto names = get_playlist_names();
            if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
            {
                Playlist pl;
                pl.name = name;
                state.playlists.push_back(pl);
                save_playlist(name, {});
                wb_sync_playlist(name, {});
                state.selected_playlist_index = (int)state.playlists.size() - 1;
                state.playlists_youtube_id.clear();
                state.current_playlist_source = PlaylistSource::PLAYLIST;
                ui_history_navigate_current(state);
                new_name[0] = '\0';
            }
        }
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar(2);
    }
    ImGui::SameLine(0.0f, m.space_2);
    if (ui_pill_button("playlist_add", "", UiIcon::Plus, ImGui::GetCursorScreenPos(),
                       ImVec2(m.control_h, m.control_h), true, 1.0f,
                       new_name[0] != '\0'))
    {
        std::string name = new_name;
        auto names = get_playlist_names();
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
        {
            Playlist pl;
            pl.name = name;
            state.playlists.push_back(pl);
            save_playlist(name, {});
            wb_sync_playlist(name, {});
            state.selected_playlist_index = (int)state.playlists.size() - 1;
            state.playlists_youtube_id.clear();
            state.current_playlist_source = PlaylistSource::PLAYLIST;
            ui_history_navigate_current(state);
            new_name[0] = '\0';
        }
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_2));
    const bool spotify_connected =
        std::filesystem::exists(p100_config_path("spotify.json"));
    {
        const char *label = spotify_connected ? "Import Spotify playlist"
                                              : "Import from Spotify";
        const ImVec2 pill_pos = ImGui::GetCursorScreenPos();
        const ImVec2 pill_size(214.0f * m.layout_scale, m.control_h);
        if (ui_pill_button("spotify_import", label, UiIcon::Download, pill_pos,
                           pill_size, false, 1.0f, true))
            ImGui::OpenPopup("##spotify_import");
        ImGui::SetCursorScreenPos(
            ImVec2(pill_pos.x, pill_pos.y + pill_size.y));
    }
    ImGui::PopStyleVar(); // head_in.alpha
    if (state.spotify_open_import_requested.exchange(false))
        ImGui::OpenPopup("##spotify_import");
    // Same frosted window as the MP3 export dialog.
    const bool sp_glass = ui_popup_glass_supported();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(m.space_4, m.space_3 + 2.0f * m.layout_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg,
                          sp_glass ? ImVec4(0, 0, 0, 0) : ui_popup_bg());
    ImGui::PushStyleColor(ImGuiCol_Border,
                          sp_glass ? ImVec4(0, 0, 0, 0) : ui_c().border_soft);
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f * m.layout_scale, 0.0f),
                                        ImVec2(540.0f * m.layout_scale, FLT_MAX));
    if (ImGui::BeginPopup("##spotify_import"))
    {
        ImDrawList *sdl = ImGui::GetWindowDrawList();
        if (sp_glass)
        {
            sdl->ChannelsSplit(2);
            sdl->ChannelsSetCurrent(1);
        }
        if (s_spotify_import_complete)
        {
            s_spotify_import_complete = false;
            ImGui::CloseCurrentPopup();
        }
        ui_push_medium(22.0f);
        ImGui::TextUnformatted("Import from Spotify");
        ImGui::PopFont();
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 430.0f * m.layout_scale);
        ImGui::TextColored(ui_c().text_muted,
                           "Pick a playlist from your Spotify library, or paste a share link. Liked Songs is included once Spotify is connected.");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, m.space_2));

        if (spotify_connected)
            ImGui::TextColored(ui_c().accent_text, "Spotify connected");
        else
            ImGui::TextColored(ui_c().text_muted, "Spotify not connected");
        if (spotify_connected)
        {
            ImGui::SameLine();
            if (ui_pill_button("spotify_refresh", "Refresh library", UiIcon::Refresh,
                               ImGui::GetCursorScreenPos(),
                               ImVec2(176.0f * m.layout_scale, m.control_h), false,
                               1.0f, !state.spotify_library_running.load()))
            {
                state.spotify_library_loaded = false;
                refresh_spotify_library(state);
            }
        }

        if (spotify_connected)
        {
            if (!state.spotify_library_loaded.load() && !state.spotify_library_running.load())
                refresh_spotify_library(state);

            if (state.spotify_library_running.load())
            {
                ImGui::TextColored(ui_c().text_muted, "Loading your Spotify playlists...");
                ui_anim_request();
            }
            else
            {
                auto error = std::atomic_load(&state.spotify_library_error);
                auto library = std::atomic_load(&state.spotify_playlists);
                if (error && !error->empty())
                {
                    ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "%s",
                                       error->c_str());
                    if (ui_pill_button("spotify_retry", "Retry", UiIcon::Refresh,
                                       ImGui::GetCursorScreenPos(),
                                       ImVec2(112.0f * m.layout_scale, m.control_h),
                                       false, 1.0f, true))
                        refresh_spotify_library(state);
                }
                else if (library && !library->empty())
                {
                    const float list_w = 430.0f * m.layout_scale;
                    const float list_h = std::min(240.0f * m.layout_scale,
                                                  ImGui::GetIO().DisplaySize.y * 0.36f);
                    ImGui::BeginChild("##spotify_library", ImVec2(list_w, list_h),
                                      ImGuiChildFlags_None,
                                      ImGuiWindowFlags_NoBackground |
                                          ImGuiWindowFlags_NoScrollWithMouse);
                    smooth_scroll_child();
                    ui_scroll_top_begin();
                    for (const auto &entry : *library)
                        spotify_library_row(state, entry, list_w - m.space_2);
                    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
                    ImGui::EndChild();
                }
                else
                {
                    ImGui::TextColored(ui_c().text_muted,
                                       "No Spotify playlists were found on this account.");
                }
            }
        }

        ImGui::Dummy(ImVec2(0.0f, m.space_2));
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
            ImGui::SetNextItemWidth(430.0f * m.layout_scale);
            ImGui::InputTextWithHint("##spotify_url", "Paste a playlist link or ID",
                                     s_spotify_url, sizeof(s_spotify_url));
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }
        if (state.spotify_import_running.load())
        {
            const SpotifyProgress progress = read_spotify_progress();
            if (progress.total > 0)
            {
                const float frac = std::min(1.0f, (float)progress.done /
                                                       (float)progress.total);
                ui_push_small();
                ImGui::TextColored(ui_c().text_muted,
                                   progress.phase == "done" ? "Matched %d / %d"
                                                            : "Matching %d / %d",
                                   progress.done, progress.total);
                ImGui::PopFont();
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ui_c().accent);
                ImGui::ProgressBar(frac, ImVec2(-1.0f, 6.0f * m.layout_scale), "");
                ImGui::PopStyleColor();
            }
            else
            {
                ImGui::TextColored(ui_c().text_muted, "Reading the Spotify playlist...");
            }
            ui_anim_request();
        }
        auto result = std::atomic_load(&state.spotify_import_result);
        if (result && !result->error.empty())
            ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "%s", result->error.c_str());
        if (!state.spotify_import_running.load() && !s_spotify_unmatched.empty())
        {
            ImGui::Dummy(ImVec2(0.0f, m.space_2));
            ImGui::TextColored(ui_c().text_muted,
                               "%d track(s) could not be matched confidently:",
                               (int)s_spotify_unmatched.size());
            const size_t shown = std::min<size_t>(s_spotify_unmatched.size(), 6);
            for (size_t i = 0; i < shown; ++i)
                ImGui::TextColored(ui_c().text_muted, "- %s",
                                   s_spotify_unmatched[i].c_str());
            if (s_spotify_unmatched.size() > shown)
                ImGui::TextColored(ui_c().text_muted, "...and %d more",
                                   (int)(s_spotify_unmatched.size() - shown));
        }
        {
            const float bh = m.control_h;
            const float import_w = 158.0f * m.layout_scale;
            const float login_w = 200.0f * m.layout_scale;
            const ImVec2 row = ImGui::GetCursorScreenPos();
            if (ui_pill_button("spotify_import_link", "Import link", UiIcon::Download,
                               row, ImVec2(import_w, bh), true, 1.0f,
                               !state.spotify_import_running.load()))
                begin_spotify_import(state);
            if (ui_pill_button("spotify_login",
                               spotify_connected ? "Reconnect Spotify" : "Sign in to Spotify",
                               UiIcon::Check,
                               ImVec2(row.x + import_w + m.space_2, row.y),
                               ImVec2(login_w, bh), false, 1.0f,
                               !state.spotify_login_running.load()))
                start_spotify_login(state);
        }
        if (state.spotify_login_running.load())
            ImGui::TextColored(ui_c().text_muted, "Waiting for Spotify sign-in...");

        if (sp_glass)
        {
            sdl->ChannelsSetCurrent(0);
            const ImVec2 wp = ImGui::GetWindowPos();
            const ImVec2 ws = ImGui::GetWindowSize();
            const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
            const ImTextureID tex = ui_popup_blur_attach(sdl, wp, wmax);
            if (tex)
                ui_popup_glass_paint(sdl, tex, wp, wmax, m.radius_md, 1.0f);
            sdl->ChannelsMerge();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    finish_spotify_import(state);

    ImGui::Dummy(ImVec2(0.0f, m.space_3));

    const float pl_row_h = std::max(m.control_h, m.row_art * 0.86f);
    auto kbd_playlists = ui_kbd::list_begin(
        "playlists_left", (int)state.playlists.size(),
        pl_row_h + ImGui::GetStyle().ItemSpacing.y, 1);
    for (int i = 0; i < (int)state.playlists.size(); ++i)
    {
        const Playlist &pl = state.playlists[i];
        const float h = pl_row_h;
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::PushID(i);
        ImGui::InvisibleButton("##playlist_item", ImVec2(w, h),
                               ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
        const bool kbd_focused = ui_kbd::row_focused(i);
        const bool hovered = ImGui::IsItemHovered() || kbd_focused;
        const bool clicked = ImGui::IsItemClicked() || ui_kbd::row_activated(i);
        const bool active = i == state.selected_playlist_index;
        if (clicked)
        {
            state.playlists_youtube_id.clear();
            state.selected_playlist_index = i;
            state.current_playlist_source = PlaylistSource::PLAYLIST;
            state.local_search_active = false;
            state.local_search_results.clear();
            state.selected_track_ids.clear();
            state.selection_context.clear();
            state.selection_anchor.clear();
            ui_history_navigate_current(state);
        }
        if ((hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ||
            ui_kbd::row_menu_requested(i))
            ImGui::OpenPopup("##playlist_ctx");

        const UiEntrance in = ui_entrance(list_start, i);
        const ImVec2 dp(pos.x + in.dx, pos.y);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        if (kbd_focused)
            dl->AddRectFilled(dp, ImVec2(dp.x + w, dp.y + h),
                              ui_with_alpha(ui_accent_u32(0.10f), in.alpha), m.radius_sm);
        else if (active)
            dl->AddRectFilled(dp, ImVec2(dp.x + w, dp.y + h),
                              ui_with_alpha(ui_accent_u32(0.13f), in.alpha), m.radius_sm);
        else if (hovered)
            dl->AddRectFilled(dp, ImVec2(dp.x + w, dp.y + h),
                              ui_with_alpha(ui_overlay_u32(0.045f), in.alpha), m.radius_sm);
        if (kbd_focused)
            ui_kbd::draw_ring(dp, ImVec2(dp.x + w, dp.y + h), m.radius_sm);
        if (active)
            dl->AddRectFilled(ImVec2(dp.x, dp.y + m.space_1),
                              ImVec2(dp.x + 3.0f * m.layout_scale, dp.y + h - m.space_1),
                              ui_with_alpha(ui_accent_u32(1.0f), in.alpha), 1.5f);
        ui_draw_icon(dl, UiIcon::Playlist,
                     ImVec2(dp.x + m.space_3 + 9.0f * m.layout_scale, dp.y + h * 0.5f),
                     18.0f * m.layout_scale,
                     ui_with_alpha(active ? ui_accent_text_u32() : ui_text_muted_u32(),
                                   in.alpha),
                     1.5f);
        const float tx = dp.x + m.space_3 + 22.0f * m.layout_scale;
        const float tw = w - (tx - dp.x) - m.space_2;
        std::string name = ui_ellipsize(g_ui_fonts.medium, 19.0f, pl.name, tw);
        dl->AddText(g_ui_fonts.medium, 19.0f * m.text_scale,
                    ImVec2(tx, dp.y + (h - 19.0f * m.text_scale * 1.2f) * 0.5f),
                    ui_with_alpha(active ? ui_accent_text_u32()
                                         : (hovered ? ui_text_u32() : ui_text_dim_u32()),
                                  in.alpha),
                    name.c_str());

        ui_playlist_context_menu(state, i, "##playlist_ctx");
        ImGui::PopID();
    }

    if (!backend_is_guest())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_3));
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "YouTube Music");
        ImGui::PopFont();
        if (state.youtube_playlists.empty())
        {
            ui_push_small();
            ImGui::TextColored(ui_c().text_muted,
                               state.youtube_playlists_loading.load()
                                   ? "Loading playlists..."
                                   : (state.settings.playlist_pull
                                          ? "No playlists found."
                                          : "Automatic loading is off."));
            ImGui::PopFont();
        }
        for (int i = 0; i < (int)state.youtube_playlists.size(); ++i)
        {
            const YouTubePlaylist &pl = state.youtube_playlists[i];
            const float h = pl_row_h;
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x;
            ImGui::PushID(500000 + i);
            ImGui::InvisibleButton("##yt_playlist_item", ImVec2(w, h),
                                   ImGuiButtonFlags_MouseButtonLeft |
                                       ImGuiButtonFlags_MouseButtonRight);
            const bool hovered = ImGui::IsItemHovered();
            const bool clicked = ImGui::IsItemClicked();
            const bool active = state.playlists_youtube_id == pl.id;
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            {
                state.playlists_youtube_id = pl.id;
                state.selected_playlist_index = -1;
                state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
                ensure_youtube_playlist_tracks(state, pl.id);
                ImGui::OpenPopup("##yt_playlist_ctx");
            }
            if (clicked)
            {
                state.playlists_youtube_id = pl.id;
                state.selected_playlist_index = -1;
                state.current_playlist_source = PlaylistSource::YOUTUBE_PLAYLIST;
                state.local_search_active = false;
                state.local_search_results.clear();
                state.selected_track_ids.clear();
                state.selection_context.clear();
                state.selection_anchor.clear();
                ensure_youtube_playlist_tracks(state, pl.id);
                ui_history_navigate_current(state);
                state.repaint_requested = true;
            }
            const UiEntrance in =
                ui_entrance(list_start, (int)state.playlists.size() + i + 1);
            const ImVec2 dp(pos.x + in.dx, pos.y);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (active)
                dl->AddRectFilled(dp, ImVec2(dp.x + w, dp.y + h),
                                  ui_with_alpha(ui_accent_u32(0.13f), in.alpha),
                                  m.radius_sm);
            else if (hovered)
                dl->AddRectFilled(dp, ImVec2(dp.x + w, dp.y + h),
                                  ui_with_alpha(ui_overlay_u32(0.045f), in.alpha),
                                  m.radius_sm);
            if (active)
                dl->AddRectFilled(ImVec2(dp.x, dp.y + m.space_1),
                                  ImVec2(dp.x + 3.0f * m.layout_scale,
                                         dp.y + h - m.space_1),
                                  ui_with_alpha(ui_accent_u32(1.0f), in.alpha), 1.5f);
            ui_draw_icon(dl, UiIcon::Video,
                         ImVec2(dp.x + m.space_3 + 9.0f * m.layout_scale,
                                dp.y + h * 0.5f),
                         18.0f * m.layout_scale,
                         ui_with_alpha(active ? ui_accent_text_u32()
                                              : ui_text_muted_u32(),
                                       in.alpha),
                         1.5f);
            const float tx = dp.x + m.space_3 + 22.0f * m.layout_scale;
            const std::string count =
                pl.count > 0 ? std::to_string(pl.count) : std::string();
            const float count_w = count.empty()
                                      ? 0.0f
                                      : g_ui_fonts.body
                                            ->CalcTextSizeA(15.0f * m.text_scale,
                                                            FLT_MAX, 0.0f,
                                                            count.c_str())
                                            .x +
                                            m.space_2;
            const float tw = w - (tx - dp.x) - count_w - m.space_2;
            const std::string name = ui_ellipsize(
                g_ui_fonts.medium, 19.0f,
                pl.title.empty() ? "Untitled" : pl.title, tw);
            dl->AddText(g_ui_fonts.medium, 19.0f * m.text_scale,
                        ImVec2(tx, dp.y + (h - 19.0f * m.text_scale * 1.2f) * 0.5f),
                        ui_with_alpha(active ? ui_accent_text_u32()
                                             : (hovered ? ui_text_u32()
                                                        : ui_text_dim_u32()),
                                      in.alpha),
                        name.c_str());
            if (!count.empty())
                dl->AddText(g_ui_fonts.body, 15.0f * m.text_scale,
                            ImVec2(dp.x + w - count_w,
                                   dp.y + (h - 15.0f * m.text_scale * 1.2f) * 0.5f),
                            ui_with_alpha(ui_text_muted_u32(), in.alpha),
                            count.c_str());
            ui_youtube_playlist_context_menu(state, pl.id, "##yt_playlist_ctx");
            ImGui::PopID();
        }
    }

    if (state.playlists.empty() && state.youtube_playlists.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_5));
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "Create a playlist above.");
        ImGui::PopFont();
    }

    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();

    const ImVec2 line_start = ImGui::GetCursorScreenPos();
    ImGui::SameLine(0.0f, gap);
    ImGui::GetWindowDrawList()->AddLine(ImVec2(line_start.x - gap * 0.5f, line_start.y),
                                        ImVec2(line_start.x - gap * 0.5f, line_start.y + ImGui::GetContentRegionAvail().y),
                                        ui_hairline_u32(), 1.0f);

    ImGui::BeginChild("PlaylistTracks", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();
    ui_scroll_top_begin();

    if (!state.playlists_youtube_id.empty())
    {
        draw_playlists_youtube_contents(state);
    }
    else if (state.selected_playlist_index < 0 || state.selected_playlist_index >= (int)state.playlists.size())
    {
        ui_empty_state(UiIcon::Playlist, "Select a playlist", "Your saved playlists live here");
    }
    else
    {
        Playlist &pl = state.playlists[state.selected_playlist_index];
        const std::vector<Track> &tracks = state.local_search_active ? state.local_search_results : pl.tracks;
        const std::string selection_context = "playlist:" + pl.name;
        if (state.selection_context != selection_context)
        {
            state.selected_track_ids.clear();
            state.selection_anchor.clear();
            state.selection_context = selection_context;
        }
        std::string meta = std::to_string(pl.tracks.size()) + (pl.tracks.size() == 1 ? " track" : " tracks");
        // Summing every track's duration each frame is O(N); memoize on the
        // cheap things that change when the playlist is edited.
        static std::string s_sum_name;
        static size_t s_sum_size = 0;
        static std::string s_sum_front, s_sum_back;
        static int s_sum_seconds = -1;
        if (pl.name != s_sum_name || pl.tracks.size() != s_sum_size ||
            (!pl.tracks.empty() && (pl.tracks.front().id != s_sum_front ||
                                    pl.tracks.back().id != s_sum_back)))
        {
            s_sum_name = pl.name;
            s_sum_size = pl.tracks.size();
            s_sum_front = pl.tracks.empty() ? "" : pl.tracks.front().id;
            s_sum_back = pl.tracks.empty() ? "" : pl.tracks.back().id;
            s_sum_seconds = ui_tracks_duration(pl.tracks);
        }
        const std::string total = ui_format_duration(s_sum_seconds);
        // The selected playlist is already highlighted in the left list, so the
        // page header shows its running time instead of repeating the name.
        ui_section_header(total.empty() ? "Playlist" : total.c_str(), meta.c_str());

        auto do_sync_toggle = [&](bool sync_on) {
            if (!state.settings.server_sync)
            {
                ui_notify(UiNotifyType::Info, "Sync is off",
                          "Turn on Settings \xE2\x86\x92 YouTube Music "
                          "\xE2\x86\x92 Sync to YouTube Music first.",
                          6.0f);
            }
            else if (sync_on)
            {
                set_playlist_sync(pl.name, false);
                ui_notify(UiNotifyType::Info, "Stopped syncing",
                          pl.name + " stays local from now on.", 4.5f);
            }
            else
            {
                set_playlist_sync(pl.name, true);
                wb_sync_playlist(pl.name, pl.tracks);
                ui_notify(UiNotifyType::Success, "Syncing playlist",
                          pl.name + " will appear in YouTube Music.", 5.0f);
            }
            state.repaint_requested = true;
        };

        const float gap = m.space_2;
        const float h = m.control_h;
        const bool sync_on = playlist_sync_enabled(pl.name);
        const float avail = ImGui::GetContentRegionAvail().x;
        const bool compact = avail < 540.0f * m.layout_scale;

        if (tracks.empty())
        {
            // No action pills to sit next to: keep the toggle visible on its
            // own, still above the empty-state message.
            const ImVec2 spos = ImGui::GetCursorScreenPos();
            const float sw = std::min(320.0f * m.layout_scale, avail);
            if (ui_pill_button("pl_sync_solo",
                               sync_on ? "Syncing to YouTube Music"
                                       : "Sync changes to YouTube Music",
                               UiIcon::Check, spos, ImVec2(sw, h), sync_on, 1.0f,
                               state.settings.server_sync))
                do_sync_toggle(sync_on);
            ImGui::SetCursorScreenPos(ImVec2(spos.x, spos.y + h));
            ImGui::Dummy(ImVec2(0.0f, m.space_2));
        }
        else
        {
            const ImVec2 row_pos = ImGui::GetCursorScreenPos();
            const float play_w = (compact ? 78.0f : 112.0f) * m.layout_scale;
            const float rename_w = (compact ? 92.0f : 104.0f) * m.layout_scale;
            const float export_w = (compact ? 82.0f : 132.0f) * m.layout_scale;
            const float sync_w = (compact ? 92.0f : 188.0f) * m.layout_scale;
            const float total_w = play_w + rename_w + export_w + sync_w + gap * 3.0f;

            float x = row_pos.x;
            float y = row_pos.y;
            if (avail > total_w)
                x += (avail - total_w) * 0.5f;

            // Flow layout: a pill that would cross the pane edge starts a new
            // row (and is clamped to the pane width) instead of overlapping or
            // spilling out of the child.
            auto place = [&](const char *id, const char *label, UiIcon icon,
                             float width, bool primary, bool enabled,
                             bool *clicked) {
                const float w = std::min(width, avail);
                if (x > row_pos.x && x + w > row_pos.x + avail)
                {
                    x = row_pos.x;
                    y += h + gap;
                }
                *clicked = ui_pill_button(id, label, icon, ImVec2(x, y),
                                          ImVec2(w, h), primary, 1.0f, enabled);
                x += w + gap;
            };

            bool play_clicked = false, rename_clicked = false;
            bool export_clicked = false, sync_clicked = false;
            place("pl_play_all", compact ? "Play" : "Play all", UiIcon::Play,
                  play_w, true, true, &play_clicked);
            place("pl_rename", "Rename", UiIcon::Pencil, rename_w, false, true,
                  &rename_clicked);
            place("pl_export_mp3", compact ? "MP3" : "Export MP3",
                  UiIcon::Download, export_w, false, true, &export_clicked);
            place("pl_sync", compact ? (sync_on ? "Synced" : "Sync")
                                     : (sync_on ? "Synced to YouTube"
                                                : "Sync to YouTube"),
                  UiIcon::Check, sync_w, sync_on, state.settings.server_sync,
                  &sync_clicked);

            if (play_clicked)
                ui_play_track(state, tracks.front(), 0);
            if (rename_clicked)
            {
                rename_index = state.selected_playlist_index;
                std::snprintf(rename_buf, sizeof(rename_buf), "%s", pl.name.c_str());
                open_rename = true;
            }
            if (export_clicked)
                open_playlist_mp3_export(state, pl.name, pl.tracks);
            if (sync_clicked)
                do_sync_toggle(sync_on);

            ImGui::SetCursorScreenPos(ImVec2(row_pos.x, y + h));
            ImGui::Dummy(ImVec2(0.0f, m.space_2));
        }

        if (!tracks.empty())
            ui_selection_bar(state, tracks, selection_context.c_str(), true, false,
                             state.selected_playlist_index);

        if (tracks.empty())
        {
            if (state.local_search_active)
                ui_empty_state(UiIcon::Search, "No matches", "Try a different search");
            else
                ui_empty_state(UiIcon::Playlist, "Playlist is empty", "Add tracks from any song's context menu");
        }
        else
        {
            const std::string reveal_key = std::string("playlist:") + pl.name +
                                           (state.local_search_active ? ":search" : "");
            const double reveal_start = ui_anim_track_list_reveal(reveal_key.c_str(), tracks);
            const int count = (int)tracks.size();
            const float row_pitch = ui_track_row_pitch(ui_elem("list_thumb", 44.0f));
            auto kbd_list = ui_kbd::list_begin("playlist_tracks", count, row_pitch, 1);
            ImGuiListClipper clipper;
            clipper.Begin(count, row_pitch);
            ui_kbd::list_include(clipper);
            int pending_move_from = -1;
            int pending_move_to = -1;
            while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
            {
                const Track &track = tracks[i];
                TrackRowOptions opt;
                opt.show_duration = true;
                opt.art_size = ui_elem("list_thumb", 44.0f);
                opt.reveal_start = reveal_start;
                // Stagger from the first visible row; see ui_reveal_base().
                opt.reveal_index = std::max(0, i - clipper.DisplayStart);
                opt.selected = state.selected_track_ids.count(track.id) > 0;
                opt.draggable = !state.local_search_active;
                opt.drag_type = "P100_PLAYLIST";
                TrackRowResult row = ui_track_row(state, track, i, opt);

                if (row.move_by != 0 && !state.local_search_active)
                {
                    const int to = i + row.move_by;
                    if (to >= 0 && to < count)
                    {
                        pending_move_from = i;
                        pending_move_to = to;
                    }
                }

                if (row.drop_received && !state.local_search_active &&
                    row.drag_from >= 0 && row.drag_from < (int)pl.tracks.size())
                {
                    Track moved = pl.tracks[row.drag_from];
                    pl.tracks.erase(pl.tracks.begin() + row.drag_from);
                    int to = std::max(0, std::min((int)pl.tracks.size(), row.drop_to));
                    pl.tracks.insert(pl.tracks.begin() + to, std::move(moved));
                    save_playlist(pl.name, pl.tracks);
                    wb_sync_playlist(pl.name, pl.tracks);
                }

                if (row.clicked)
                {
                    if (row.shift_clicked && !state.selection_anchor.empty())
                    {
                        int anchor_idx = -1;
                        for (int j = 0; j < count; ++j)
                        {
                            if (tracks[j].id == state.selection_anchor)
                            {
                                anchor_idx = j;
                                break;
                            }
                        }
                        if (anchor_idx >= 0)
                        {
                            const int lo = std::min(anchor_idx, i);
                            const int hi = std::max(anchor_idx, i);
                            for (int j = lo; j <= hi; ++j)
                                state.selected_track_ids.insert(tracks[j].id);
                        }
                        else
                        {
                            state.selected_track_ids.insert(track.id);
                            state.selection_anchor = track.id;
                        }
                    }
                    else if (row.ctrl_clicked)
                    {
                        if (state.selected_track_ids.count(track.id))
                            state.selected_track_ids.erase(track.id);
                        else
                            state.selected_track_ids.insert(track.id);
                        state.selection_anchor = track.id;
                    }
                    else
                    {
                        state.selected_track_ids.clear();
                        state.selection_anchor.clear();
                    }
                }
            }
            if (pending_move_from >= 0 && !state.local_search_active &&
                pending_move_from < (int)pl.tracks.size())
            {
                Track moved = pl.tracks[pending_move_from];
                pl.tracks.erase(pl.tracks.begin() + pending_move_from);
                const int to = std::max(0, std::min((int)pl.tracks.size(), pending_move_to));
                pl.tracks.insert(pl.tracks.begin() + to, std::move(moved));
                save_playlist(pl.name, pl.tracks);
                wb_sync_playlist(pl.name, pl.tracks);
                ui_kbd::row_clicked(to);
            }
            ImGui::Dummy(ImVec2(0.0f, m.space_4));
        }
    }

    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();

    if (!g_pending_rename_name.empty())
    {
        const int idx = find_playlist_by_name(state, g_pending_rename_name);
        g_pending_rename_name.clear();
        if (idx >= 0)
        {
            rename_index = idx;
            std::snprintf(rename_buf, sizeof(rename_buf), "%s",
                          state.playlists[idx].name.c_str());
            open_rename = true;
            state.selected_playlist_index = idx;
        }
    }
    if (!g_pending_export_name.empty())
    {
        const int idx = find_playlist_by_name(state, g_pending_export_name);
        const bool xspf = g_pending_export_xspf;
        g_pending_export_name.clear();
        if (idx >= 0)
        {
            state.selected_playlist_index = idx;
            begin_export_popup(state, idx, xspf);
        }
    }

    if (open_rename)
        ImGui::OpenPopup("Rename playlist###RenamePlaylistPopup");

    if (ImGui::BeginPopupModal("Rename playlist###RenamePlaylistPopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::PushItemWidth(260.0f * m.layout_scale);
        const bool submitted = ImGui::InputText("##renameinput", rename_buf, sizeof(rename_buf),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopItemWidth();
        bool close = submitted;
        if (!submitted)
        {
            if (ui_primary_button("Rename", ImVec2(100.0f * m.layout_scale, m.button_h)))
                close = true;
            ImGui::SameLine();
            if (ui_ghost_button("Cancel", ImVec2(90.0f * m.layout_scale, m.button_h)))
            {
                rename_index = -1;
                close = true;
            }
        }
        if (close && rename_index >= 0 && rename_index < (int)state.playlists.size())
        {
            std::string name(rename_buf);
            const std::string old = state.playlists[rename_index].name;
            auto names = get_playlist_names();
            if (!name.empty() && name != old && std::find(names.begin(), names.end(), name) == names.end())
            {
                rename_playlist(old, name);
                wb_rename_playlist(old, name);
                state.playlists[rename_index].name = name;
            }
            rename_index = -1;
            ImGui::CloseCurrentPopup();
        }
        else if (close)
        {
            rename_index = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Export playlist###ExportPlaylistPopup", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize))
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "%s",
                           (s_export.xspf ? "XSPF playlist file" : "M3U playlist file"));
        ImGui::PopFont();
        ImGui::PushItemWidth(360.0f * m.layout_scale);
        const bool submitted = ImGui::InputText("##exportpath", s_export.path,
                                                sizeof(s_export.path),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopItemWidth();
        bool do_export = submitted;
        bool close = submitted;
        if (!submitted)
        {
            if (ui_primary_button("Export", ImVec2(100.0f * m.layout_scale, m.button_h)))
            {
                do_export = true;
                close = true;
            }
            ImGui::SameLine();
            if (ui_ghost_button("Cancel", ImVec2(90.0f * m.layout_scale, m.button_h)))
                close = true;
        }
        if (close)
        {
            if (do_export && s_export.index >= 0 &&
                s_export.index < (int)state.playlists.size())
            {
                export_playlist_file(state.playlists[s_export.index], s_export.path,
                                     s_export.xspf);
            }
            s_export.index = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}
