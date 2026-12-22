#pragma once

// System governor for automatic background lyric sync.
//
// Decides whether the background helper may run right now. The decision logic
// is pure (unit-testable via Snapshot); collect_snapshot() supplies platform
// metrics on Windows/Linux and leaves unavailable metrics at -1 (ignored).

#include <cstdint>
#include <string>
#include <vector>

namespace syncgov
{

struct Config
{
    bool ac_power_only = true;
    bool idle_only_tier3 = true;
    double idle_seconds = 300.0;
    double cooldown_seconds = 45.0;
    int cpu_load_pct = 50;
    int gpu_load_pct = 45;
    int min_free_vram_mb = 0; // 0 => auto: min(2048 MB, 40% total VRAM)
    std::string process_blocklist =
        "obs64.exe,obs32.exe,obs.exe,blender.exe,adobe premiere pro.exe,"
        "premiere pro.exe,resolve.exe,davinci resolve.exe";
};

struct Snapshot
{
    double now = 0.0;
    bool game_blocked = false;
    std::string blocked_process;
    bool foreground_fullscreen_other = false;
    bool system_busy = false;
    bool on_battery = false;
    bool battery_saver = false;
    bool gamemode_active = false;
    // Negative or < 0 means unavailable / ignored.
    double gpu_load_pct = -1.0;
    double cpu_load_pct = -1.0;
    int free_vram_mb = -1;
    int total_vram_mb = -1;
    double idle_seconds = -1.0;
};

struct State
{
    double calm_since = -1.0;
    double pause_until = -1.0;
};

enum class Decision
{
    Allow,
    PausedGame,
    PausedLoad,
    PausedPower,
    PausedBatterySaver,
    PausedCooldown,
    PausedUserPause,
    PausedIdleGate,
};

const char *reason_label(Decision d);
int effective_min_free_vram_mb(const Config &cfg, int total_vram_mb);

// `manual_override` bypasses every pause (manual Auto-sync / Re-sync click).
// `tier3` marks idle library backfill, which may be gated on user idleness.
Decision evaluate(const Config &cfg, State &state, const Snapshot &snap,
                  bool manual_override, bool tier3 = false);

// Human-readable live status for Settings, e.g. "Paused (game detected)".
std::string decision_text(const Config &cfg, State &state, const Snapshot &snap,
                          bool tier3 = false);

// Platform snapshot collection. Call every 2-3 seconds; it keeps its own
// previous CPU counters and returns smoothed load values. `device_id` selects
// a GPU adapter when available.
struct Runtime;
Runtime &runtime();
void reset_runtime();
Snapshot collect_snapshot(Runtime &rt, const Config &cfg, int device_id, double now);
Snapshot collect_snapshot(const Config &cfg, int device_id, double now);

// User pause helpers (used by Settings "Pause 1h").
void set_pause_seconds(State &state, double now, double seconds);
bool is_paused(const State &state, double now);
double pause_remaining(const State &state, double now);

std::string lowercase_ascii(std::string s);
// Pure helper for the Windows fullscreen/busy signal: the app's own
// fullscreen window (same PID) must never block background sync.
bool should_pause_for_foreground(bool fullscreen_or_busy_signal,
                                 uint32_t foreground_pid, uint32_t self_pid);
std::vector<std::string> parse_blocklist(const std::string &text);
bool process_name_matches_blocklist(const std::string &process_name,
                                    const std::string &blocklist);

} // namespace syncgov
