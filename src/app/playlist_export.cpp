#include "app_internal.h"

#include "imgui.h"
#include "json_util.h"
#include "paths.h"
#include "tasks.h"
#include "ui.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_notify.h"
#include "ui_theme.h"
#include "ytdlp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef P100_WINDOWS
#include "win_process.h"
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{

struct ExportDialog
{
    bool open_request = false;
    AppState *state = nullptr;
    std::string name;
    std::vector<Track> tracks;
    char path[1024] = "";
};

ExportDialog g_dialog;
// The progress card can be tucked away while a long export keeps running.
bool g_progress_hidden = false;

std::string expand_tilde(const std::string &p)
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

std::string home_dir()
{
#ifdef P100_WINDOWS
    const char *home = getenv("USERPROFILE");
#else
    const char *home = getenv("HOME");
#endif
    return (home && *home) ? home : ".";
}

std::string safe_folder_name(const std::string &name)
{
    std::string out;
    for (unsigned char c : name)
    {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*')
            out += '_';
        else
            out += (char)c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    if (out.empty())
        out = "playlist";
    return out;
}

std::string default_export_dir(const std::string &playlist)
{
    return home_dir() + "/Music/crossfade/" + safe_folder_name(playlist);
}

bool is_regular_file(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

std::string find_ffmpeg()
{
    if (const char *env = getenv("P100_FFMPEG"); env && *env)
        return env;
#ifdef P100_WINDOWS
    const char *exe = "ffmpeg.exe";
#else
    const char *exe = "ffmpeg";
#endif
    const std::vector<std::string> dirs = {
        p100_exe_dir(),
        p100_share_dir(),
        p100_share_dir() + "/runtime",
    };
    for (const auto &dir : dirs)
    {
        const std::string candidate = dir + "/" + exe;
        if (is_regular_file(candidate))
            return candidate;
    }
    return ""; // the helper also checks PATH
}

std::string export_script_path()
{
    return p100_share_dir() + "/scripts/crossfade-export-playlist.py";
}

std::map<std::string, std::string> read_kv_file(const std::string &path)
{
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

int kv_int(const std::map<std::string, std::string> &kv, const char *key, int fallback = 0)
{
    auto it = kv.find(key);
    if (it == kv.end())
        return fallback;
    try
    {
        return std::stoi(it->second);
    }
    catch (...)
    {
        return fallback;
    }
}

bool write_manifest(const std::string &path, const AppState &state,
                    const std::string &playlist, const std::string &dest,
                    const std::string &ffmpeg, const std::string &ytdlp,
                    const std::vector<Track> &tracks)
{
    std::ostringstream out;
    out << "{\"playlist\":\"" << jsonutil::escape(playlist) << "\","
        << "\"destination\":\"" << jsonutil::escape(dest) << "\","
        << "\"audio_cache\":\"" << jsonutil::escape(p100_config_path("audio_cache")) << "\","
        << "\"browser\":\"" << jsonutil::escape(state.settings.ytdl_browser) << "\","
        << "\"ffmpeg\":\"" << jsonutil::escape(ffmpeg) << "\","
        << "\"ytdlp\":\"" << jsonutil::escape(ytdlp) << "\","
        << "\"quality\":\"320k\",\"tracks\":[";
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        if (i)
            out << ',';
        out << jsonutil::track_json(tracks[i]);
    }
    out << "]}";
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.good())
        return false;
    file << out.str();
    return file.good();
}

int run_helper(const std::vector<std::string> &args, const std::string &log_path)
{
#ifdef P100_WINDOWS
    // Do not route this through cmd.exe: a quoted executable as the first
    // token is re-parsed by cmd /c and the helper never starts. CreateProcess
    // gets the argv quoting directly instead.
    auto quote = [](const std::string &arg) {
        std::string out = "\"";
        for (char c : arg)
        {
            if (c == '"')
                out += "\\\"";
            else
                out += c;
        }
        out += '"';
        return out;
    };
    std::string command_line;
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i)
            command_line += ' ';
        command_line += quote(args[i]);
    }
    std::string output;
    const int rc = winproc::direct_capture(command_line, output);
    if (!output.empty())
    {
        std::ofstream out(log_path + ".stdout", std::ios::binary | std::ios::trunc);
        if (out.good())
            out << output;
    }
    return rc;
#else
    const pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0)
    {
        // Keep the helper's own log clean: its log file is written by Python.
        const std::string redirect = log_path + ".stdout";
        const int fd = open(redirect.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
        if (fd >= 0)
        {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2)
                close(fd);
        }
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

void remove_if_exists(const std::string &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

void open_playlist_mp3_export(AppState &state, const std::string &name,
                              const std::vector<Track> &tracks)
{
    g_dialog.state = &state;
    g_dialog.name = name;
    g_dialog.tracks = tracks;
    g_dialog.open_request = true;
    const std::string def = default_export_dir(name);
    std::snprintf(g_dialog.path, sizeof(g_dialog.path), "%s", def.c_str());
    state.repaint_requested = true;
}

void start_playlist_export(AppState &state, const std::string &name,
                           const std::vector<Track> &tracks,
                           const std::string &destination)
{
    if (state.playlist_export_running.exchange(true))
    {
        ui_notify(UiNotifyType::Info, "Export already running",
                  "Wait for the current playlist export to finish.", 4.0f);
        return;
    }
    auto fail = [&](const std::string &message) {
        state.playlist_export_running = false;
        ui_notify(UiNotifyType::Error, "Export failed", message, 7.0f);
    };
    if (tracks.empty())
    {
        fail("This playlist has no tracks.");
        return;
    }
    std::string dest = expand_tilde(destination);
    while (!dest.empty() && (dest.back() == '/' || dest.back() == '\\'))
        dest.pop_back();
    if (dest.empty())
    {
        fail("Choose a destination folder.");
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(dest, ec);
    if (ec || !std::filesystem::is_directory(dest, ec))
    {
        fail("Could not create " + dest);
        return;
    }
    const std::string script = export_script_path();
    if (!is_regular_file(script))
    {
        fail("The MP3 export helper is missing. Reinstall crossfade.");
        return;
    }
    const std::string python = backend_python_path();
    if (!is_regular_file(python))
    {
        fail("The Python runtime was not found. Reinstall crossfade.");
        return;
    }

    const std::string manifest = p100_config_path("playlist-export.json");
    const std::string progress = p100_config_path("playlist-export-progress.txt");
    const std::string result = p100_config_path("playlist-export-result.txt");
    const std::string log = p100_config_path("playlist-export.log");
    const std::string cancel = p100_config_path("playlist-export-cancel.txt");
    remove_if_exists(progress);
    remove_if_exists(result);
    remove_if_exists(cancel);
    remove_if_exists(log);
    remove_if_exists(log + ".stdout");

    const std::string ffmpeg = find_ffmpeg();
    if (!write_manifest(manifest, state, name, dest, ffmpeg, ytdlp_binary_path(), tracks))
    {
        fail("Could not write the export manifest into the config folder.");
        return;
    }
    {
        // Record what was queued; the helper appends its own lines after this.
        std::ofstream queued(log, std::ios::binary | std::ios::app);
        if (queued.good())
            queued << "queued: " << tracks.size() << " tracks from \"" << name
                   << "\" -> " << dest << "\n";
    }

    state.playlist_export_name = name;
    state.playlist_export_dest = dest;
    state.playlist_export_current.clear();
    state.playlist_export_done = 0;
    state.playlist_export_total = (int)tracks.size();
    state.playlist_export_failed = 0;
    state.playlist_export_cancelled = false;
    state.playlist_export_finished = false;
    state.playlist_export_exit = 0;
    g_progress_hidden = false;

    std::vector<std::string> args = {
        python, script,
        "--manifest", manifest,
        "--progress", progress,
        "--result", result,
        "--log", log,
        "--cancel", cancel,
    };
    AppState *sp = &state;
    tasks::spawn("playlist-export", [sp, args, log]() {
        const int rc = run_helper(args, log);
        sp->playlist_export_exit.store(rc, std::memory_order_relaxed);
        sp->playlist_export_finished.store(true, std::memory_order_release);
        sp->repaint_requested = true;
    });

    ui_notify(UiNotifyType::Info, "Exporting playlist",
              std::to_string(tracks.size()) + " track" +
                  (tracks.size() == 1 ? "" : "s") + " → " + dest,
              5.0f);
    state.repaint_requested = true;
}

void cancel_playlist_export(AppState &state)
{
    if (!state.playlist_export_running.load())
        return;
    if (state.playlist_export_cancelled.exchange(true))
        return;
    std::ofstream out(p100_config_path("playlist-export-cancel.txt"),
                      std::ios::binary | std::ios::trunc);
    out << "cancel\n";
    ui_notify(UiNotifyType::Info, "Cancelling export",
              "It stops after the current track.", 4.0f);
    state.repaint_requested = true;
}

void playlist_export_poll(AppState &state)
{
    static auto s_last = std::chrono::steady_clock::time_point{};
    if (!state.playlist_export_running.load(std::memory_order_relaxed))
        return;

    const bool finished = state.playlist_export_finished.load(std::memory_order_acquire);
    const auto now = std::chrono::steady_clock::now();
    if (!finished && now - s_last < std::chrono::milliseconds(250))
        return;
    s_last = now;

    const std::string progress_path = p100_config_path("playlist-export-progress.txt");
    const auto kv = read_kv_file(progress_path);
    if (!kv.empty())
    {
        const int total = kv_int(kv, "total", state.playlist_export_total.load());
        if (total > 0)
            state.playlist_export_total = total;
        state.playlist_export_done = kv_int(kv, "done", state.playlist_export_done.load());
        state.playlist_export_failed = kv_int(kv, "failed", state.playlist_export_failed.load());
        auto it = kv.find("current");
        if (it != kv.end())
            state.playlist_export_current = it->second;
    }

    if (!finished)
    {
        state.repaint_requested = true;
        return;
    }

    const int exit_code = state.playlist_export_exit.load();
    const auto result = read_kv_file(p100_config_path("playlist-export-result.txt"));
    const int exported = kv_int(result, "exported", 0);
    const int skipped = kv_int(result, "skipped", 0);
    const int failed = kv_int(result, "failed", state.playlist_export_failed.load());
    const bool cancelled = kv_int(result, "cancelled", 0) != 0 ||
                           state.playlist_export_cancelled.load();
    std::string error;
    auto error_it = result.find("error");
    if (error_it != result.end())
        error = error_it->second;

    state.playlist_export_running = false;
    state.playlist_export_finished = false;
    state.playlist_export_cancelled = false;
    g_progress_hidden = false;
    remove_if_exists(p100_config_path("playlist-export-cancel.txt"));

    const std::string dest = state.playlist_export_dest;
    if (result.empty())
    {
        ui_notify(UiNotifyType::Error, "Export failed",
                  "The export helper stopped unexpectedly (exit " +
                      std::to_string(exit_code) + "). See playlist-export.log.", 9.0f);
    }
    else if (cancelled)
    {
        ui_notify(UiNotifyType::Info, "Export canceled",
                  std::to_string(exported) + " exported, " +
                      std::to_string(skipped) + " already there.",
                  6.0f);
    }
    else if (exported == 0 && failed == 0)
    {
        ui_notify(UiNotifyType::Warning, "Nothing exported",
                  error.empty() ? "No tracks were queued for this export."
                                : error,
                  8.0f);
    }
    else if (failed > 0)
    {
        ui_notify(UiNotifyType::Warning,
                  "Export finished with " + std::to_string(failed) +
                      (failed == 1 ? " failure" : " failures"),
                  (error.empty() ? dest : (error + "\n" + dest)), 10.0f);
    }
    else
    {
        ui_notify(UiNotifyType::Success, "Playlist exported",
                  std::to_string(exported) + " track" +
                      (exported == 1 ? "" : "s") +
                      (skipped > 0 ? " (" + std::to_string(skipped) + " already present)" : "") +
                      " → " + dest,
                  8.0f);
    }
    state.repaint_requested = true;
}

void draw_playlist_export_popup(AppState &state)
{
    if (g_dialog.open_request)
    {
        g_dialog.open_request = false;
        ImGui::OpenPopup("Export playlist as MP3###PlaylistMp3Export");
    }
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
    if (!ImGui::BeginPopupModal("Export playlist as MP3###PlaylistMp3Export", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize |
                                    ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoTitleBar))
    {
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        return;
    }

    // Same glass treatment as the track context menu: items on channel 1, the
    // blurred backdrop painted last into channel 0 so it uses the final size.
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (glass)
    {
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
    }
    float fade = 1.0f;
    if (ui_animations_enabled())
    {
        static double s_start = -1.0;
        if (ImGui::IsWindowAppearing() || s_start < 0.0)
            s_start = ImGui::GetTime();
        fade = (float)std::min(1.0, (ImGui::GetTime() - s_start) /
                                       ui_anim_duration(0.16));
        if (fade < 1.0f)
            ui_anim_request();
    }
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fade);

    const bool busy = state.playlist_export_running.load();
    ui_push_medium(22.0f);
    ImGui::TextUnformatted("Export playlist as MP3");
    ImGui::PopFont();
    ui_push_small();
    ImGui::TextColored(ui_c().text_dim, "%s", g_dialog.name.c_str());
    ImGui::TextColored(ui_c().text_muted,
                       "One MP3 per track, 320 kbps, ID3 tags and cover art.");
    if (!busy)
    {
        const int n = (int)g_dialog.tracks.size();
        ImGui::TextColored(ui_c().text_muted, "%d track%s", n, n == 1 ? "" : "s");
    }
    ImGui::PopFont();
    if (busy)
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_2));
        ImGui::TextColored(ui_c().text_muted,
                           "An export is already running.");
    }
    else
    {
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
            ImGui::SetNextItemWidth(460.0f * m.layout_scale);
            ImGui::InputText("##mp3exportpath", g_dialog.path, sizeof(g_dialog.path));
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted,
                           "Tracks are saved as Artist - Title.mp3 with an .m3u8 index.");
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(0.0f, m.space_3));
    ImGui::Dummy(ImVec2(0.0f, m.space_1));
    {
        const float bh = m.button_h;
        const float export_w = 150.0f * m.layout_scale;
        const float cancel_w = 132.0f * m.layout_scale;
        const ImVec2 row = ImGui::GetCursorScreenPos();
        if (ui_pill_button("mp3_export_go", "Export", UiIcon::Download, row,
                           ImVec2(export_w, bh), true, 1.0f, !busy))
        {
            if (g_dialog.state)
                start_playlist_export(*g_dialog.state, g_dialog.name, g_dialog.tracks,
                                      g_dialog.path);
            g_dialog.tracks.clear();
            ImGui::CloseCurrentPopup();
        }
        if (ui_pill_button("mp3_export_cancel", busy ? "Close" : "Cancel", UiIcon::Close,
                           ImVec2(row.x + export_w + m.space_2, row.y),
                           ImVec2(cancel_w, bh), false, 1.0f, true))
        {
            g_dialog.tracks.clear();
            ImGui::CloseCurrentPopup();
        }
    }

    if (glass)
    {
        dl->ChannelsSetCurrent(0);
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
        const ImTextureID tex = ui_popup_blur_attach(dl, wp, wmax);
        if (tex)
            ui_popup_glass_paint(dl, tex, wp, wmax, m.radius_md, fade);
        dl->ChannelsMerge();
    }
    ImGui::PopStyleVar(); // ImGuiStyleVar_Alpha
    ImGui::EndPopup();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void draw_playlist_export_progress(AppState &state)
{
    static float s_show = 0.0f;
    static bool s_was_running = false;
    const UiMetrics &m = ui_m();
    ImGuiIO &io = ImGui::GetIO();
    const bool running = state.playlist_export_running.load();
    float dt = io.DeltaTime;
    if (!(dt > 0.0f) || dt > 0.1f)
        dt = 1.0f / 60.0f;
    if (running)
        s_was_running = true;
    if (!s_was_running)
        return;
    const float speed = 1.0f / std::max(0.001f, ui_anim_duration(0.22f));
    if (!ui_animations_enabled())
        s_show = running ? 1.0f : 0.0f;
    else
        s_show += std::min(speed * dt, std::max(-speed * dt, (running ? 1.0f : 0.0f) - s_show));
    if (!running && s_show <= 0.01f)
    {
        s_show = 0.0f;
        s_was_running = false;
        g_progress_hidden = false;
        return;
    }
    if (running || s_show > 0.0f)
        ui_anim_request();
    const float vis = std::max(0.0f, std::min(1.0f, s_show));
    const float width = std::min(460.0f * m.layout_scale, io.DisplaySize.x - 32.0f);
    const float bar_top = io.DisplaySize.y - m.bottom_h - 14.0f * m.layout_scale;
    const bool glass = ui_popup_glass_supported();

    // Collapsed state: a small chip just above the player bar, click to reopen.
    if (g_progress_hidden)
    {
        const float chip_w = 230.0f * m.layout_scale;
        const float chip_h = 34.0f * m.layout_scale;
        ImGui::SetNextWindowPos(
            ImVec2(io.DisplaySize.x - 20.0f * m.layout_scale, bar_top),
            ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        ImGui::SetNextWindowSize(ImVec2(chip_w, chip_h), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, chip_h * 0.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, vis);
        ImVec4 chip_bg = ui_popup_bg();
        chip_bg.w *= vis;
        ImVec4 chip_border = ui_c().border_soft;
        chip_border.w *= vis;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, chip_bg);
        ImGui::PushStyleColor(ImGuiCol_Border, chip_border);
        ImGui::Begin("##playlist_export_chip", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoScrollbar);
        ImGui::InvisibleButton("##chip", ImVec2(chip_w, chip_h));
        const bool hovered = ImGui::IsItemHovered();
        const bool clicked = ImGui::IsItemClicked();
        const int total = std::max(1, state.playlist_export_total.load());
        const int done = std::min(total, state.playlist_export_done.load());
        char label[64];
        std::snprintf(label, sizeof(label), "Exporting %d / %d", done, total);
        ImDrawList *cdl = ImGui::GetWindowDrawList();
        const ImVec2 cp = ImGui::GetWindowPos();
        const float frac = (float)done / (float)total;
        cdl->AddRectFilled(ImVec2(cp.x + 14.0f, cp.y + chip_h - 6.0f),
                           ImVec2(cp.x + chip_w - 14.0f, cp.y + chip_h - 3.0f),
                           ui_overlay_u32(0.12f * vis), chip_h * 0.5f);
        if (frac > 0.0f)
            cdl->AddRectFilled(ImVec2(cp.x + 14.0f, cp.y + chip_h - 6.0f),
                               ImVec2(cp.x + 14.0f + (chip_w - 28.0f) * frac,
                                      cp.y + chip_h - 3.0f),
                               ui_accent_u32(0.85f * vis), chip_h * 0.5f);
        ui_push_small();
        ImGui::SetCursorScreenPos(ImVec2(cp.x + 14.0f, cp.y + chip_h * 0.5f - 12.0f));
        ImGui::TextColored(hovered ? ui_c().text : ui_c().text_dim, "%s", label);
        ImGui::PopFont();
        if (hovered)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
        if (clicked)
            g_progress_hidden = false;
        return;
    }

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, bar_top), ImGuiCond_Always,
                            ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
    if (glass)
    {
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    }
    else
    {
        ImVec4 card_bg = ui_popup_bg();
        card_bg.w *= vis;
        ImVec4 card_border = ui_c().border_soft;
        card_border.w *= vis;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, card_bg);
        ImGui::PushStyleColor(ImGuiCol_Border, card_border);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.space_4, m.space_3));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::Begin("##playlist_export_progress", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoNav);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, vis);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (glass)
    {
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
    }
    if (ImGui::IsWindowAppearing())
        ImGui::SetWindowFocus(); // keep the card above the player bar
    ImGui::TextUnformatted("Exporting playlist as MP3");
    ui_push_small();
    ImGui::TextColored(ui_c().text_muted, "%s", state.playlist_export_name.c_str());
    ImGui::PopFont();
    const int total = std::max(1, state.playlist_export_total.load());
    const int done = std::min(total, state.playlist_export_done.load());
    const float frac = (float)done / (float)total;
    ui_push_small();
    ImGui::TextColored(ui_c().text_muted, "%d / %d tracks", done, total);
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ui_c().accent);
    ImGui::ProgressBar(frac, ImVec2(-1.0f, 6.0f * m.layout_scale), "");
    ImGui::PopStyleColor();
    if (!state.playlist_export_current.empty())
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "%s",
                           state.playlist_export_current.c_str());
        ImGui::PopFont();
    }
    if (state.playlist_export_cancelled.load())
    {
        ui_push_small();
        ImGui::TextColored(ui_c().text_muted, "Stopping after this track...");
        ImGui::PopFont();
    }
    else
    {
        const float bh = m.control_h;
        const float cancel_w = 152.0f * m.layout_scale;
        const float hide_w = 108.0f * m.layout_scale;
        const ImVec2 row = ImGui::GetCursorScreenPos();
        if (ui_pill_button("export_cancel", "Cancel export", UiIcon::Close, row,
                           ImVec2(cancel_w, bh), false, vis, true))
            cancel_playlist_export(state);
        if (ui_pill_button("export_hide", "Hide", UiIcon::ChevronUp,
                           ImVec2(row.x + cancel_w + m.space_2, row.y),
                           ImVec2(hide_w, bh), false, vis, true))
            g_progress_hidden = true;
    }
    if (glass)
    {
        dl->ChannelsSetCurrent(0);
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
        const ImTextureID tex = ui_popup_blur_attach(dl, wp, wmax);
        if (tex)
            ui_popup_glass_paint(dl, tex, wp, wmax, m.radius_md, vis);
        dl->ChannelsMerge();
    }
    ImGui::PopStyleVar(); // ImGuiStyleVar_Alpha
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}
