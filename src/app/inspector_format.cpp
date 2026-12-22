#include "inspector_format.h"

#include <cstdio>

namespace inspector
{

std::string format_autosync_snapshot(const AutosyncSnapshot &s)
{
    char buf[320];
    std::string out;
    std::snprintf(buf, sizeof(buf),
                  "enabled=%d onnx=%d state=%s auto=%d manual=%d tier=%d kind=%s "
                  "track=%s stage=\"%s\" percent=%d",
                  s.enabled ? 1 : 0, s.onnx_compiled ? 1 : 0,
                  s.busy ? "Running" : "Idle", s.auto_started ? 1 : 0,
                  s.manual ? 1 : 0, s.tier,
                  s.kind == 1 ? "mix" : "align",
                  s.track_id.empty() ? "-" : s.track_id.c_str(),
                  s.stage.empty() ? "-" : s.stage.c_str(), s.percent);
    out += buf;
    std::snprintf(buf, sizeof(buf), " sync=%d/%d governor=\"%s\"", s.synced,
                  s.total, s.governor_reason.c_str());
    out += buf;
    if (s.paused_one_hour)
    {
        std::snprintf(buf, sizeof(buf), " paused_1h=1 remaining=%.0fs",
                      s.pause_remaining_sec);
        out += buf;
    }
    else
        out += " paused_1h=0";
    std::snprintf(buf, sizeof(buf),
                  " queue=%d/%d/%d cpu=%.1f gpu=%.1f vram=%d/%d idle=%.0f "
                  "battery=%d saver=%d game=%d busy_sys=%d fullscreen=%d",
                  s.queue_now, s.queue_upnext, s.queue_backfill, s.cpu_pct,
                  s.gpu_pct, s.free_vram_mb, s.total_vram_mb, s.idle_sec,
                  s.on_battery ? 1 : 0, s.battery_saver ? 1 : 0,
                  s.game_blocked ? 1 : 0, s.system_busy ? 1 : 0,
                  s.foreground_fullscreen ? 1 : 0);
    out += buf;
    if (!s.blocked_process.empty())
        out += " blocked=\"" + s.blocked_process + "\"";
    if (s.has_result)
    {
        std::snprintf(buf, sizeof(buf), " result=%s lines=%d",
                      s.result_track.empty() ? "-" : s.result_track.c_str(),
                      s.result_lines);
        out += buf;
    }
    if (!s.last_error.empty())
        out += " error=\"" + s.last_error + "\"";
    out += " ep=" + (s.ep.empty() ? std::string("auto") : s.ep);
    std::snprintf(buf, sizeof(buf), " threads=%d device=%d", s.threads,
                  s.device_id);
    out += buf;
    return out;
}

} // namespace inspector
