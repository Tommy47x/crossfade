#pragma once

// Plain snapshot structures and pure formatters for the F3/F4 developer
// overlays. Kept free of UI/app dependencies so unit tests can exercise the
// formatters directly.

#include <string>
#include <vector>

namespace inspector
{

struct AutosyncSnapshot
{
    bool enabled = true;
    bool onnx_compiled = false;
    bool busy = false;
    bool auto_started = false;
    bool manual = false;
    int tier = 0;
    int kind = 0; // 0 = lyric alignment, 1 = AutoMix analysis
    std::string track_id;
    std::string stage;
    int percent = 0;
    bool paused_one_hour = false;
    double pause_remaining_sec = 0.0;
    int synced = 0;
    int total = 0;
    std::string governor_reason;

    bool game_blocked = false;
    std::string blocked_process;
    bool on_battery = false;
    bool battery_saver = false;
    bool foreground_fullscreen = false;
    bool system_busy = false;
    double cpu_pct = -1.0;
    double gpu_pct = -1.0;
    double idle_sec = -1.0;
    int free_vram_mb = -1;
    int total_vram_mb = -1;

    int queue_now = 0;
    int queue_upnext = 0;
    int queue_backfill = 0;
    std::vector<std::string> queue_tracks; // "T<tier> track_id"

    bool has_result = false;
    std::string result_track;
    int result_lines = 0;
    std::string last_error;
    std::string error_track;

    std::string helper_path;
    std::string ep;
    int threads = 0;
    int device_id = 0;
};

std::string format_autosync_snapshot(const AutosyncSnapshot &s);

} // namespace inspector
