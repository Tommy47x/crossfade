#include "sync_governor.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <dxgi1_4.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

namespace syncgov
{

std::string lowercase_ascii(std::string s)
{
    for (char &c : s)
        if ((unsigned char)c < 0x80)
            c = (char)std::tolower((unsigned char)c);
    return s;
}

bool should_pause_for_foreground(bool fullscreen_or_busy_signal,
                                 uint32_t foreground_pid, uint32_t self_pid)
{
    if (!fullscreen_or_busy_signal)
        return false;
    if (foreground_pid != 0 && foreground_pid == self_pid)
        return false;
    return true;
}

std::vector<std::string> parse_blocklist(const std::string &text)
{
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string t = lowercase_ascii(cur);
        while (!t.empty() && std::isspace((unsigned char)t.front()))
            t.erase(t.begin());
        while (!t.empty() && std::isspace((unsigned char)t.back()))
            t.pop_back();
        if (t.empty())
            return;
        // Allow both "obs64.exe" and "obs64" entries to match either way.
        if (t.size() > 4 && t.compare(t.size() - 4, 4, ".exe") == 0)
            t = t.substr(0, t.size() - 4);
        if (std::find(out.begin(), out.end(), t) == out.end())
            out.push_back(t);
        cur.clear();
    };
    for (char c : text)
    {
        if (c == ',' || c == ';' || c == '\n' || c == '\r')
            flush();
        else
            cur.push_back(c);
    }
    flush();
    return out;
}

bool process_name_matches_blocklist(const std::string &process_name,
                                    const std::string &blocklist)
{
    const std::vector<std::string> entries = parse_blocklist(blocklist);
    if (entries.empty())
        return false;
    std::string low = lowercase_ascii(process_name);
    while (!low.empty() && std::isspace((unsigned char)low.front()))
        low.erase(low.begin());
    while (!low.empty() && std::isspace((unsigned char)low.back()))
        low.pop_back();
    if (low.size() > 4 && low.compare(low.size() - 4, 4, ".exe") == 0)
        low = low.substr(0, low.size() - 4);
    if (low == "crossfade" || low == "crossfade-align")
        return false;
    for (const std::string &e : entries)
        if (low == e)
            return true;
    return false;
}

int effective_min_free_vram_mb(const Config &cfg, int total_vram_mb)
{
    if (cfg.min_free_vram_mb > 0)
        return cfg.min_free_vram_mb;
    if (total_vram_mb <= 0)
        return 0;
    const int pct = (int)std::lround((double)total_vram_mb * 0.40);
    return std::max(0, std::min(2048, pct));
}

const char *reason_label(Decision d)
{
    switch (d)
    {
    case Decision::Allow: return "Running";
    case Decision::PausedGame: return "Paused (game/fullscreen detected)";
    case Decision::PausedLoad: return "Paused (CPU/GPU/VRAM busy)";
    case Decision::PausedPower: return "Paused (on battery)";
    case Decision::PausedBatterySaver: return "Paused (battery saver)";
    case Decision::PausedCooldown: return "Paused (waiting for calm cooldown)";
    case Decision::PausedUserPause: return "Paused (Pause 1h)";
    case Decision::PausedIdleGate: return "Paused (waiting for PC idle)";
    }
    return "Paused";
}

Decision evaluate(const Config &cfg, State &state, const Snapshot &snap,
                  bool manual_override, bool tier3)
{
    if (manual_override)
        return Decision::Allow;
    if (state.pause_until > snap.now)
        return Decision::PausedUserPause;

    auto reset_calm = [&]() { state.calm_since = -1.0; };
    auto note_calm = [&]() {
        if (state.calm_since < 0.0)
            state.calm_since = snap.now;
    };

    if (snap.game_blocked || snap.foreground_fullscreen_other ||
        snap.system_busy || snap.gamemode_active)
    {
        reset_calm();
        return Decision::PausedGame;
    }
    if (cfg.ac_power_only && snap.on_battery)
    {
        reset_calm();
        return Decision::PausedPower;
    }
    if (snap.battery_saver)
    {
        reset_calm();
        return Decision::PausedBatterySaver;
    }
    const bool gpu_busy = snap.gpu_load_pct >= 0.0 &&
                          snap.gpu_load_pct > (double)cfg.gpu_load_pct;
    const bool cpu_busy = snap.cpu_load_pct >= 0.0 &&
                          snap.cpu_load_pct > (double)cfg.cpu_load_pct;
    const int min_vram = effective_min_free_vram_mb(cfg, snap.total_vram_mb);
    const bool vram_low = snap.free_vram_mb >= 0 && min_vram > 0 &&
                          snap.free_vram_mb < min_vram;
    if (gpu_busy || cpu_busy || vram_low)
    {
        reset_calm();
        return Decision::PausedLoad;
    }

    const bool idle_ok = snap.idle_seconds < 0.0 ||
                         snap.idle_seconds >= cfg.idle_seconds;
    if (tier3 && cfg.idle_only_tier3 && !idle_ok)
    {
        note_calm();
        return Decision::PausedIdleGate;
    }

    note_calm();
    if (snap.now - state.calm_since < cfg.cooldown_seconds)
        return Decision::PausedCooldown;
    return Decision::Allow;
}

std::string decision_text(const Config &cfg, State &state, const Snapshot &snap,
                          bool tier3)
{
    const Decision d = evaluate(cfg, state, snap, false, tier3);
    if (d == Decision::Allow)
        return "Running";
    std::string label = reason_label(d);
    if (d == Decision::PausedGame && !snap.blocked_process.empty())
        label += ": " + snap.blocked_process;
    return label;
}

void set_pause_seconds(State &state, double now, double seconds)
{
    state.pause_until = seconds > 0.0 ? now + seconds : -1.0;
}

bool is_paused(const State &state, double now)
{
    return state.pause_until > now;
}

double pause_remaining(const State &state, double now)
{
    return std::max(0.0, state.pause_until - now);
}

// ---------------------------------------------------------------------------
// Platform metric collection
// ---------------------------------------------------------------------------
struct Runtime
{
#ifdef _WIN32
    uint64_t prev_idle = 0, prev_kernel = 0, prev_user = 0;
    uint64_t prev_self_kernel = 0, prev_self_user = 0;
    uint64_t prev_proc_tick = 0;
    bool have_cpu = false;
    double cpu_ema = -1.0;
    // Fallback idle tracking. Some Windows sessions (remote/automation/
    // phantom input) keep GetLastInputInfo() pinned near 0 even when the
    // pointer and foreground window never change. Track quiet time from
    // actual pointer/window/button changes and use it once the API proves
    // stuck pinned at zero.
    bool idle_probe_init = false;
    POINT last_cursor{};
    HWND last_foreground = nullptr;
    ULONGLONG quiet_since = 0;
    double last_api_idle = -1.0;
    int api_pinned_zero_samples = 0;
#else
    uint64_t prev_total = 0, prev_idle = 0;
    bool have_cpu = false;
    double cpu_ema = -1.0;
#endif
};

Runtime &runtime()
{
    static Runtime rt;
    return rt;
}

void reset_runtime()
{
    runtime() = Runtime{};
}

namespace
{
#ifdef _WIN32
std::string wide_to_utf8(const wchar_t *w)
{
    if (!w || !*w)
        return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return "";
    std::string out((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string process_name_for_pid(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return "";
    wchar_t buf[1024];
    DWORD len = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    std::string name;
    if (QueryFullProcessImageNameW(h, 0, buf, &len))
    {
        const std::wstring full(buf, len);
        const size_t slash = full.find_last_of(L"\\/");
        std::wstring base = slash == std::wstring::npos ? full : full.substr(slash + 1);
        name = wide_to_utf8(base.c_str());
    }
    CloseHandle(h);
    return name;
}

std::string foreground_process_name(DWORD &pid_out)
{
    pid_out = 0;
    HWND fg = GetForegroundWindow();
    if (!fg)
        return "";
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    pid_out = pid;
    if (pid == 0)
        return "";
    return process_name_for_pid(pid);
}

void sample_windows(Runtime &rt, Snapshot &snap, const Config &cfg, int device_id)
{
    // Foreground fullscreen / system busy. Explicitly ignore when Crossfade
    // itself owns the foreground window so its own fullscreen views never block.
    DWORD fg_pid = 0;
    const std::string fg_name = foreground_process_name(fg_pid);
    const DWORD self_pid = GetCurrentProcessId();
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns)))
    {
        const bool signal = quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
                            quns == QUNS_PRESENTATION_MODE || quns == QUNS_BUSY;
        if (should_pause_for_foreground(signal, (uint32_t)fg_pid, (uint32_t)self_pid))
            snap.foreground_fullscreen_other = true;
    }
    snap.system_busy = snap.foreground_fullscreen_other;

    // Blocklist: foreground process, plus scan running processes for borderless
    // games/recorders the user listed (excluding our own processes).
    if (!fg_name.empty() && fg_pid != self_pid &&
        process_name_matches_blocklist(fg_name, cfg.process_blocklist))
    {
        snap.game_blocked = true;
        snap.blocked_process = fg_name;
    }
    if (!snap.game_blocked)
    {
        HANDLE snap_h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap_h != INVALID_HANDLE_VALUE)
        {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap_h, &pe))
            {
                do
                {
                    if (pe.th32ProcessID == self_pid)
                        continue;
                    const std::string name = wide_to_utf8(pe.szExeFile);
                    if (process_name_matches_blocklist(name, cfg.process_blocklist))
                    {
                        snap.game_blocked = true;
                        snap.blocked_process = name;
                        break;
                    }
                } while (Process32NextW(snap_h, &pe));
            }
            CloseHandle(snap_h);
        }
    }

    // Power / battery.
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps))
    {
        if (ps.ACLineStatus == 0)
            snap.on_battery = true;
        if ((ps.SystemStatusFlag & 1) != 0) // SYSTEM_STATUS_FLAG_POWER_SAVE
            snap.battery_saver = true;
    }

    // User idle time. Trust GetLastInputInfo()
    // while it advances; if it stays pinned near 0 despite an unchanged
    // pointer/foreground window, fall back to observed quiet time so idle
    // backfill still starts on sessions with phantom input.
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    double api_idle = -1.0;
    if (GetLastInputInfo(&lii))
    {
        const DWORD now_tick = GetTickCount();
        if (now_tick >= lii.dwTime)
            api_idle = (double)(now_tick - lii.dwTime) / 1000.0;
    }
    const ULONGLONG tick64 = GetTickCount64();
    POINT cur{};
    const bool have_cursor = GetCursorPos(&cur) != 0;
    const HWND fg = GetForegroundWindow();
    bool pointer_moved = false;
    bool foreground_changed = false;
    if (rt.idle_probe_init)
    {
        if (have_cursor && (cur.x != rt.last_cursor.x || cur.y != rt.last_cursor.y))
            pointer_moved = true;
        if (fg != rt.last_foreground)
            foreground_changed = true;
    }
    else
    {
        rt.idle_probe_init = true;
        rt.quiet_since = tick64;
    }
    bool button_down = false;
    for (int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2,
                   VK_RETURN, VK_SPACE, VK_SHIFT, VK_CONTROL, VK_MENU})
    {
        if ((GetAsyncKeyState(vk) & 0x8000) != 0)
        {
            button_down = true;
            break;
        }
    }
    // Also treat any currently held normal key as activity (letters/digits/
    // arrows) so held-key navigation is never mistaken for idle fallback.
    if (!button_down)
    {
        for (int vk = 'A'; vk <= 'Z' && !button_down; ++vk)
            if ((GetAsyncKeyState(vk) & 0x8000) != 0)
                button_down = true;
        for (int vk = VK_LEFT; vk <= VK_DOWN && !button_down; ++vk)
            if ((GetAsyncKeyState(vk) & 0x8000) != 0)
                button_down = true;
    }
    if (pointer_moved || foreground_changed || button_down)
        rt.quiet_since = tick64;
    if (have_cursor)
        rt.last_cursor = cur;
    rt.last_foreground = fg;
    if (api_idle >= 0.0)
    {
        if (api_idle < 1.0)
            ++rt.api_pinned_zero_samples;
        else
            rt.api_pinned_zero_samples = 0;
        rt.last_api_idle = api_idle;
        const double quiet_sec =
            rt.quiet_since > 0 ? (double)(tick64 - rt.quiet_since) / 1000.0 : 0.0;
        if (rt.api_pinned_zero_samples >= 4)
            snap.idle_seconds = quiet_sec;
        else
            snap.idle_seconds = api_idle;
    }

    // CPU load: system-wide minus Crossfade's own share, smoothed over polls.
    FILETIME idle_ft{}, kernel_ft{}, user_ft{};
    if (GetSystemTimes(&idle_ft, &kernel_ft, &user_ft))
    {
        auto ft64 = [](const FILETIME &ft) -> uint64_t {
            return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
        };
        const uint64_t idle = ft64(idle_ft);
        const uint64_t kernel = ft64(kernel_ft);
        const uint64_t user = ft64(user_ft);
        uint64_t self_k = 0, self_u = 0;
        if (HANDLE hp = GetCurrentProcess())
        {
            FILETIME c, e, k, u;
            if (GetProcessTimes(hp, &c, &e, &k, &u))
            {
                self_k = ft64(k);
                self_u = ft64(u);
            }
        }
        const uint64_t proc_tick = GetTickCount64();
        if (rt.have_cpu)
        {
            const uint64_t d_idle = idle >= rt.prev_idle ? idle - rt.prev_idle : 0;
            const uint64_t d_kernel = kernel >= rt.prev_kernel ? kernel - rt.prev_kernel : 0;
            const uint64_t d_user = user >= rt.prev_user ? user - rt.prev_user : 0;
            const uint64_t total = d_kernel + d_user;
            if (total > 0)
            {
                const double sys_pct = 100.0 * (double)(total - std::min(total, d_idle)) /
                                       (double)total;
                const uint64_t d_self = (self_k >= rt.prev_self_kernel ? self_k - rt.prev_self_kernel : 0) +
                                        (self_u >= rt.prev_self_user ? self_u - rt.prev_self_user : 0);
                const uint64_t dt_ticks = proc_tick > rt.prev_proc_tick ? proc_tick - rt.prev_proc_tick : 0;
                const int ncpu = std::max(1, (int)std::thread::hardware_concurrency());
                double self_pct = 0.0;
                if (dt_ticks > 0)
                    self_pct = 100.0 * (double)d_self / ((double)dt_ticks * (double)ncpu);
                const double cur = std::clamp(sys_pct - self_pct, 0.0, 100.0);
                rt.cpu_ema = rt.cpu_ema < 0.0 ? cur : rt.cpu_ema * 0.55 + cur * 0.45;
                snap.cpu_load_pct = rt.cpu_ema;
            }
        }
        rt.prev_idle = idle;
        rt.prev_kernel = kernel;
        rt.prev_user = user;
        rt.prev_self_kernel = self_k;
        rt.prev_self_user = self_u;
        rt.prev_proc_tick = proc_tick;
        rt.have_cpu = true;
    }

    // Dedicated VRAM via DXGI (free budget approximation). GPU utilization is
    // not exposed by DXGI; leaving gpu_load_pct < 0 makes the governor ignore
    // that metric safely.
    IDXGIFactory1 *factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) && factory)
    {
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            if (!adapter)
                break;
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            const bool is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (is_software)
            {
                adapter->Release();
                continue;
            }
            const int idx = (int)i;
            if (device_id >= 0 && idx == device_id)
            {
                snap.total_vram_mb = (int)(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
                IDXGIAdapter3 *a3 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), (void **)&a3)) && a3)
                {
                    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                    if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                    {
                        const uint64_t free_bytes =
                            info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0;
                        snap.free_vram_mb = (int)(free_bytes / (1024ULL * 1024ULL));
                    }
                    a3->Release();
                }
                adapter->Release();
                break;
            }
            if (device_id < 0 || (device_id == 0 && snap.total_vram_mb <= 0))
            {
                snap.total_vram_mb = (int)(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
            }
            adapter->Release();
        }
        factory->Release();
    }
}
#else
void sample_linux(Runtime &rt, Snapshot &snap, const Config &cfg)
{
    // CPU load from /proc/stat.
    std::ifstream stat("/proc/stat");
    std::string line;
    if (std::getline(stat, line) && line.rfind("cpu ", 0) == 0)
    {
        std::istringstream ss(line.substr(4));
        uint64_t vals[8] = {0};
        for (int i = 0; i < 8 && (ss >> vals[i]); ++i) {}
        const uint64_t idle = vals[3] + vals[4];
        const uint64_t total = vals[0] + vals[1] + vals[2] + vals[3] + vals[4] + vals[5] + vals[6] + vals[7];
        if (rt.have_cpu && total > rt.prev_total)
        {
            const uint64_t dt = total - rt.prev_total;
            const uint64_t di = idle >= rt.prev_idle ? idle - rt.prev_idle : 0;
            const double cur = std::clamp(100.0 * (double)(dt - std::min(dt, di)) / (double)dt, 0.0, 100.0);
            rt.cpu_ema = rt.cpu_ema < 0.0 ? cur : rt.cpu_ema * 0.55 + cur * 0.45;
            snap.cpu_load_pct = rt.cpu_ema;
        }
        rt.prev_total = total;
        rt.prev_idle = idle;
        rt.have_cpu = true;
    }
    // AC power: any mains supply online. If no supply info exists treat as AC.
    DIR *pd = opendir("/sys/class/power_supply");
    if (pd)
    {
        bool found_mains = false;
        bool any_online = false;
        while (dirent *ent = readdir(pd))
        {
            if (strncmp(ent->d_name, "A", 1) != 0 && strncmp(ent->d_name, "AC", 2) != 0)
                continue;
            const std::string typep = std::string("/sys/class/power_supply/") + ent->d_name + "/type";
            std::ifstream tf(typep);
            std::string type;
            if (!(tf >> type) || type != "Mains")
                continue;
            found_mains = true;
            const std::string onlinep = std::string("/sys/class/power_supply/") + ent->d_name + "/online";
            std::ifstream of(onlinep);
            int online = 0;
            if (of >> online)
                any_online = any_online || online != 0;
        }
        closedir(pd);
        if (found_mains && !any_online)
            snap.on_battery = true;
    }
    // Feral GameMode: gamemoded running or its client env marker.
    if (const char *env = std::getenv("GAMESCOPE_WAYLAND_DISPLAY"))
        if (*env)
            snap.gamemode_active = true;
    DIR *proc = opendir("/proc");
    if (proc)
    {
        while (dirent *ent = readdir(proc))
        {
            if (!std::isdigit((unsigned char)ent->d_name[0]))
                continue;
            const std::string comm = std::string("/proc/") + ent->d_name + "/comm";
            std::ifstream cf(comm);
            std::string name;
            if (!(cf >> name))
                continue;
            if (name == "gamemoded" || name == "gamemoderun")
                snap.gamemode_active = true;
            if (process_name_matches_blocklist(name, cfg.process_blocklist))
            {
                snap.game_blocked = true;
                snap.blocked_process = name;
            }
        }
        closedir(proc);
    }
    // User idle fallback: unavailable without X11/Wayland query helper.
    snap.idle_seconds = -1.0;
    snap.gpu_load_pct = -1.0;
    snap.free_vram_mb = -1;
}
#endif
} // namespace

Snapshot collect_snapshot(Runtime &rt, const Config &cfg, int device_id, double now)
{
    Snapshot snap;
    snap.now = now;
#ifdef _WIN32
    sample_windows(rt, snap, cfg, device_id);
#else
    (void)device_id;
    sample_linux(rt, snap, cfg);
#endif
    return snap;
}

Snapshot collect_snapshot(const Config &cfg, int device_id, double now)
{
    return collect_snapshot(runtime(), cfg, device_id, now);
}

} // namespace syncgov
