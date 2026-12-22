#include "app/inspector_format.h"
#include "app/sync_governor.h"
#include "app/sync_queue.h"
#include "test_util.h"

#include <string>
#include <vector>

using namespace syncgov;
using namespace syncsched;
using testutil::check;

static Config calm_config()
{
    Config c;
    c.cooldown_seconds = 45.0;
    c.idle_only_tier3 = true;
    c.ac_power_only = true;
    c.cpu_load_pct = 50;
    c.gpu_load_pct = 45;
    c.min_free_vram_mb = 0;
    return c;
}

static Snapshot calm_snapshot(double now)
{
    Snapshot s;
    s.now = now;
    s.cpu_load_pct = 10.0;
    s.gpu_load_pct = 10.0;
    s.free_vram_mb = 1500;
    s.total_vram_mb = 2048;
    s.idle_seconds = 600.0;
    return s;
}

int main()
{
    // ---- Governor: game / fullscreen / blocklist + self exclusion ----
    {
        Config cfg = calm_config();
        State st;
        Snapshot snap = calm_snapshot(100.0);
        check(evaluate(cfg, st, snap, false) == Decision::PausedCooldown,
              "first calm evaluation waits for hysteresis cooldown");
        snap.now = 146.0;
        check(evaluate(cfg, st, snap, false) == Decision::Allow,
              "calm after 45s hysteresis allows sync");

        snap.game_blocked = true;
        snap.blocked_process = "obs64.exe";
        check(evaluate(cfg, st, snap, false) == Decision::PausedGame,
              "blocklist/game pauses background sync");
        snap.game_blocked = false;
        snap.blocked_process.clear();
        snap.now = 150.0;
        check(evaluate(cfg, st, snap, false) == Decision::PausedCooldown,
              "game exit restarts calm cooldown");
        snap.now = 196.0;
        check(evaluate(cfg, st, snap, false) == Decision::Allow,
              "calm after game exit allows again");

        snap.foreground_fullscreen_other = true;
        check(evaluate(cfg, st, snap, false) == Decision::PausedGame,
              "other-process fullscreen pauses");
        check(!should_pause_for_foreground(true, 4242, 4242),
              "Crossfade own fullscreen PID is excluded");
        check(should_pause_for_foreground(true, 9001, 4242),
              "another process fullscreen blocks");
        check(!should_pause_for_foreground(false, 9001, 4242),
              "non-fullscreen other process does not block");

        check(process_name_matches_blocklist("obs64.exe", cfg.process_blocklist),
              "process blocklist matches exe names");
        check(process_name_matches_blocklist("Blender.EXE", cfg.process_blocklist),
              "process blocklist is case-insensitive");
        check(!process_name_matches_blocklist("crossfade.exe", "crossfade.exe"),
              "blocklist never matches Crossfade itself");
    }

    // ---- Judge: manual override bypasses pause/game/load ----
    {
        Config cfg = calm_config();
        State st;
        set_pause_seconds(st, 100.0, 3600.0);
        Snapshot snap = calm_snapshot(200.0);
        check(evaluate(cfg, st, snap, false) == Decision::PausedUserPause,
              "Pause 1h blocks automatic sync");
        snap.game_blocked = true;
        snap.cpu_load_pct = 99.0;
        check(evaluate(cfg, st, snap, true) == Decision::Allow,
              "manual Auto-sync/Re-sync bypasses governor and Pause 1h");
    }

    // ---- Power / battery gating ----
    {
        Config cfg = calm_config();
        State st;
        Snapshot snap = calm_snapshot(10.0);
        st.calm_since = 0.0;
        snap.on_battery = true;
        check(evaluate(cfg, st, snap, false) == Decision::PausedPower,
              "AC-only pauses on battery");
        cfg.ac_power_only = false;
        snap.now = 110.0;
        check(evaluate(cfg, st, snap, false) == Decision::PausedCooldown,
              "clearing power pause requires calm cooldown");
        snap.now = 160.0;
        check(evaluate(cfg, st, snap, false) == Decision::Allow,
              "battery allowed when AC-only is off");
        snap.battery_saver = true;
        check(evaluate(cfg, st, snap, false) == Decision::PausedBatterySaver,
              "battery saver pauses even on AC");
    }

    // ---- CPU / GPU / VRAM load + hysteresis ----
    {
        Config cfg = calm_config();
        State st;
        Snapshot snap = calm_snapshot(10.0);
        check(effective_min_free_vram_mb(cfg, 2048) == 819,
              "auto VRAM threshold is min(2GB, 40% total)");
        check(effective_min_free_vram_mb(cfg, 8192) == 2048,
              "auto VRAM threshold caps at 2GB");
        snap.cpu_load_pct = 60.0;
        check(evaluate(cfg, st, snap, false) == Decision::PausedLoad,
              "high non-Crossfade CPU pauses");
        snap.cpu_load_pct = 10.0;
        snap.gpu_load_pct = 70.0;
        check(evaluate(cfg, st, snap, false) == Decision::PausedLoad,
              "high GPU pauses");
        snap.gpu_load_pct = 10.0;
        snap.free_vram_mb = 100;
        check(evaluate(cfg, st, snap, false) == Decision::PausedLoad,
              "low free VRAM pauses");
        snap.free_vram_mb = 1500;
        snap.now = 20.0;
        check(evaluate(cfg, st, snap, false) == Decision::PausedCooldown,
              "load spike resets calm timer");
        snap.now = 70.0;
        check(evaluate(cfg, st, snap, false) == Decision::Allow,
              "calm after load clears");
    }

    // ---- Tier 3 optional idle gate ----
    {
        Config cfg = calm_config();
        State st;
        Snapshot snap = calm_snapshot(60.0);
        st.calm_since = 0.0;
        snap.idle_seconds = 60.0;
        check(evaluate(cfg, st, snap, false, false) == Decision::Allow,
              "Tier 1/2 unaffected by idle gate");
        check(evaluate(cfg, st, snap, false, true) == Decision::PausedIdleGate,
              "Tier 3 gated until user idle");
        snap.idle_seconds = 400.0;
        check(evaluate(cfg, st, snap, false, true) == Decision::Allow,
              "Tier 3 runs after 5 min idle");
        cfg.idle_only_tier3 = false;
        snap.idle_seconds = 0.0;
        check(evaluate(cfg, st, snap, false, true) == Decision::Allow,
              "idle gate disabled allows Tier 3");
    }

    // ---- 3-tier queue: dedup, dwell, lookahead, backfill order, skip ----
    {
        Queue q;
        QueueItem p1{"A", "keyA", Tier::NowPlaying, 100.0, 0};
        check(q.add(p1, 100.0), "add now playing");
        check(!q.add(p1, 100.0), "dedup queued (track_id, cache_key)");
        check(q.add(QueueItem{"A", "keyA2", Tier::UpNext, 100.0, 0}, 100.0),
              "different cache key is a distinct dedup entry");
        q.clear();
        check(q.add(p1, 100.0), "re-add now playing");
        QueueItem out;
        check(!q.peek_ready(105.0, 6.0, out), "Tier 1 dwell timer holds launch");
        check(q.peek_ready(106.0, 6.0, out) && out.track_id == "A",
              "Tier 1 ready after 6s dwell");
        q.mark_active("A", "keyA");
        check(q.contains("A", "keyA"), "active key is deduplicated");
        check(!q.add(p1, 110.0), "cannot queue an active job");
        q.clear_active("A", "keyA");
        check(q.add(p1, 106.0), "can queue again after active completes");

        // Skip cancel while still inside dwell window.
        Queue q2;
        q2.add(QueueItem{"old", "k", Tier::NowPlaying, 100.0, 0}, 100.0);
        q2.remove_pending_track("old");
        check(!q2.peek_ready(120.0, 6.0, out), "skip cancels unstarted Tier 1 job");

        // Tier 2 lookahead.
        Queue q3;
        q3.add(QueueItem{"next1", "k1", Tier::UpNext, 100.0, 0}, 100.0);
        q3.add(QueueItem{"next2", "k2", Tier::UpNext, 100.0, 0}, 100.0);
        check(q3.pop_ready(101.0, 6.0, out) && out.track_id == "next1",
              "Tier 2 looks ahead in order");
        check(q3.pop_ready(101.0, 6.0, out) && out.track_id == "next2",
              "Tier 2 second lookahead track");

        // Tier 1 pending blocks Tier 2 during dwell; ready Tier 1 wins.
        Queue q4;
        q4.add(QueueItem{"now", "kn", Tier::NowPlaying, 100.0, 0}, 100.0);
        q4.add(QueueItem{"next", "knext", Tier::UpNext, 100.0, 0}, 100.0);
        check(!q4.peek_ready(103.0, 6.0, out),
              "fresh Tier 1 dwell holds lower tiers");
        check(q4.pop_ready(106.0, 6.0, out) && out.track_id == "now",
              "Tier 1 wins once dwell elapses");
        check(q4.pop_ready(106.0, 6.0, out) && out.track_id == "next",
              "Tier 2 runs after Tier 1");

        // Tier 3 ordering (liked/most-played passed first by caller).
        Queue q5;
        q5.add(QueueItem{"liked", "a", Tier::Backfill, 10.0, 1}, 10.0);
        q5.add(QueueItem{"played", "b", Tier::Backfill, 10.0, 2}, 10.0);
        q5.add(QueueItem{"other", "c", Tier::Backfill, 10.0, 3}, 10.0);
        check(q5.pop_ready(20.0, 6.0, out) && out.track_id == "liked",
              "Tier 3 backfill preserves liked/played order");
        check(q5.pop_ready(20.0, 6.0, out) && out.track_id == "played",
              "Tier 3 second candidate");
        check(q5.pop_ready(20.0, 6.0, out) && out.track_id == "other",
              "Tier 3 third candidate");

        // Promote a queued Tier 3 track when it becomes Now Playing.
        Queue q6;
        q6.add(QueueItem{"t", "k", Tier::Backfill, 10.0, 0}, 10.0);
        q6.add(QueueItem{"t", "k", Tier::NowPlaying, 0.0, 0}, 200.0);
        check(!q6.peek_ready(204.0, 6.0, out), "promotion restarts dwell");
        check(q6.pop_ready(206.0, 6.0, out) && out.tier == Tier::NowPlaying,
              "promoted now-playing entry wins");
    }

    // ---- F4 Auto-Sync Inspector snapshot formatter ----
    {
        inspector::AutosyncSnapshot s;
        s.enabled = true;
        s.onnx_compiled = true;
        s.busy = true;
        s.auto_started = true;
        s.tier = 3;
        s.kind = 1;
        s.track_id = "abc123";
        s.stage = "Analyzing";
        s.percent = 42;
        s.synced = 7;
        s.total = 20;
        s.governor_reason = "Idle backfill";
        s.paused_one_hour = true;
        s.pause_remaining_sec = 3599.0;
        s.queue_now = 1;
        s.queue_upnext = 0;
        s.queue_backfill = 4;
        s.cpu_pct = 18.5;
        s.gpu_pct = 40.0;
        s.free_vram_mb = 1200;
        s.total_vram_mb = 4096;
        s.idle_sec = 420.0;
        s.last_error = "decode failed";
        s.ep = "dml";
        s.threads = 8;
        const std::string line = inspector::format_autosync_snapshot(s);
        check(line.find("state=Running") != std::string::npos &&
                  line.find("tier=3") != std::string::npos &&
                  line.find("kind=mix") != std::string::npos &&
                  line.find("track=abc123") != std::string::npos &&
                  line.find("percent=42") != std::string::npos &&
                  line.find("sync=7/20") != std::string::npos,
              "F4 snapshot formatter carries scheduler state");
        check(line.find("paused_1h=1") != std::string::npos &&
                  line.find("queue=1/0/4") != std::string::npos &&
                  line.find("cpu=18.5") != std::string::npos &&
                  line.find("gpu=40.0") != std::string::npos &&
                  line.find("vram=1200/4096") != std::string::npos &&
                  line.find("error=\"decode failed\"") != std::string::npos &&
                  line.find("ep=dml") != std::string::npos,
              "F4 snapshot formatter carries governor/queue/helper fields");
        inspector::AutosyncSnapshot idle;
        idle.busy = false;
        idle.synced = 1;
        idle.total = 2;
        const std::string idle_line = inspector::format_autosync_snapshot(idle);
        check(idle_line.find("state=Idle") != std::string::npos &&
                  idle_line.find("paused_1h=0") != std::string::npos &&
                  idle_line.find("state=Running") == std::string::npos,
              "F4 idle snapshot omits running state");
    }

    if (testutil::failures == 0)
        std::printf("sync_scheduler: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
