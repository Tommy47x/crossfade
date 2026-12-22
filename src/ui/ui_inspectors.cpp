#include "ui.h"
#include "ui_theme.h"

#include "app/app_internal.h"
#include "app/auto_sync.h"
#include "app/inspector_format.h"
#include "playback/automix.h"
#include "power.h"
#include "mix_settings.h"
#include "ytdlp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

// ----------------------------------------------------------------------
// Developer overlays:
//   F3 - AutoMix Inspector: live transition plan, sidecar analysis, structure
//        sections, planner gates and the recent AutoMix decision ring.
//   F4 - Auto-Sync Inspector: scheduler/queue/governor/helper live state.
// Both windows are session-only, default OFF, and return before doing any
// work (no snapshot gathering, no ImGui calls) while closed.
// ----------------------------------------------------------------------

namespace
{
ImVec4 inspector_err_col()
{
    return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
}

void inspector_hint(const char *text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text_muted);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
    ImGui::TextWrapped("%s", text ? text : "");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

bool load_inspector_sidecar(const std::string &track_id, automix::MixAnalysis &out)
{
    if (track_id.empty())
        return false;
    const std::string audio = find_cached_audio_path(track_id);
    if (audio.empty())
        return false;
    const std::string beat_model =
        g_state.settings.automix_analyzer == 1 ? automix::default_beat_model_path()
                                               : std::string();
    return automix::load_cached_mix_analysis(audio, beat_model, out);
}

void draw_analysis_block(const char *label, const automix::MixAnalysis *a,
                         bool have)
{
    ImGui::SeparatorText(label);
    if (!have || !a)
    {
        ImGui::TextColored(ui_c().text_muted, "No cached analysis");
        return;
    }
    ImGui::Text("BPM %.2f (conf %.2f)   Key %s / %s   sources %s / %s",
                a->bpm, a->bpm_confidence, a->key.c_str(), a->camelot.c_str(),
                a->beat_source.c_str(), a->key_source.c_str());
    ImGui::Text("Trim %.2f..%.2f   Cues in %.2f out %.2f   Vocal %.2f..%.2f",
                a->trim_start_sec, a->trim_end_sec, a->mix_in_sec,
                a->mix_out_sec, a->first_vocal_sec, a->last_vocal_sec);
    ImGui::Text("Beats %zu   Downbeats %zu   Sections %zu   schema v%d/%d",
                a->beat_times.size(), a->downbeat_times.size(),
                a->sections.size(), a->schema_version,
                a->analyzer_schema_version);
    if (!a->sections.empty())
    {
        const std::string child_id = std::string("##sections_") + label;
        if (ImGui::BeginChild(child_id.c_str(),
                              ImVec2(0, 86.0f * ui_m().layout_scale), true))
        {
            for (const automix::MixSection &sec : a->sections)
                ImGui::Text("%6.2f - %6.2f  %-10s  energy %.2f  novelty %.2f",
                            sec.start_sec, sec.end_sec, sec.label_hint.c_str(),
                            (double)sec.energy, (double)sec.novelty);
            ImGui::EndChild();
        }
    }
}
} // namespace

void draw_automix_inspector(AppState &state)
{
    if (!state.show_automix_inspector)
        return;

    const UiMetrics &m = ui_m();
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::SetNextWindowSize(ImVec2(880.0f * m.layout_scale, 660.0f * m.layout_scale),
                             ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("AutoMix Inspector (F3)", &state.show_automix_inspector,
                      ImGuiWindowFlags_NoCollapse))
    {
        ImGui::End();
        return;
    }

    const bool pending = g_cf.pending.load();
    const bool active = g_cf.active.load();
    const automix::TransitionPlan plan = g_cf.mix_plan;
    const char *phase = pending ? "Pending" : (active ? "Fading" : "Idle");
    double progress = 0.0;
    if ((pending || active) && g_cf.seconds > 0.0)
    {
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          g_cf.start)
                .count();
        progress = std::clamp(elapsed / g_cf.seconds, 0.0, 1.0);
    }

    automix::MixAnalysis out_a, in_a;
    const bool have_a =
        load_inspector_sidecar(state.current_track_id, out_a);
    const bool have_b = load_inspector_sidecar(g_cf.automix_next_id, in_a);

    const std::string snapshot = automix::format_mix_snapshot(
        have_a ? &out_a : nullptr, have_b ? &in_a : nullptr, plan, phase);

    ImGui::Text("State: %s   pending=%d active=%d   mode=%s", phase,
                pending ? 1 : 0, active ? 1 : 0,
                state.settings.automix_enabled ? "On" : "Off");
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy snapshot"))
        ImGui::SetClipboardText(snapshot.c_str());
    ImGui::Text("Track: %s  (%s)", state.current_title.c_str(),
                g_state.current_track_id.c_str());
    ImGui::Text("Next:  %s  (%s)", g_cf.automix_next_title.empty()
                                      ? "-"
                                      : g_cf.automix_next_title.c_str(),
                g_cf.automix_next_id.empty() ? "-" : g_cf.automix_next_id.c_str());
    if (pending || active)
        ImGui::ProgressBar((float)progress, ImVec2(0.0f, 0.0f), nullptr);
    if (!plan.reason.empty())
    {
        ImGui::Text("Plan: %s   reason=\"%s\"",
                    automix::mode_name(plan.mode), plan.reason.c_str());
        ImGui::Text("Cues out %.2fs in %.2fs  fade %.2fs  ratio %.4f  bars %d",
                    plan.out_start_sec, plan.in_start_sec, plan.duration_sec,
                    plan.target_speed_ratio, plan.bar_count);
        ImGui::Text("BassSwap %d  VocalDip %d  WarmFilter %d  Clash %.2f  "
                    "Compat %.2f  StemBridge %d",
                    plan.use_bass_swap ? 1 : 0, plan.use_vocal_dip ? 1 : 0,
                    plan.use_warm_filter ? 1 : 0, plan.vocal_clash_score,
                    plan.compatibility_score, plan.use_stem_bridge ? 1 : 0);
    }

    automix::PlannerInput pin;
    pin.out = have_a ? &out_a : nullptr;
    pin.in = have_b ? &in_a : nullptr;
    pin.out_duration_sec = have_a ? out_a.duration_sec : 0.0;
    pin.in_duration_sec = have_b ? in_a.duration_sec : 0.0;
    pin.respect_album_order = state.settings.automix_respect_album;
    pin.podcast = state.current_tab == Tab::Podcasts;
    pin.long_mix = pin.out_duration_sec > 900.0 || pin.in_duration_sec > 900.0;
    pin.exclusive_audio = state.settings.audio_exclusive;
    pin.fullscreen_video = state.video_active || state.video_loading.load();
    pin.low_power = power::low_power();
    pin.trim_silence = state.settings.automix_trim_silence;
    pin.bass_swap_enabled = state.settings.automix_bass_swap;
    pin.bass_swap_supported = true;
    pin.playback_speed = state.settings.playback_speed;
    pin.fallback_crossfade_sec = mixsettings::fallback_crossfade_sec(state.settings);
    pin.max_tempo_shift_pct = state.settings.automix_max_tempo_pct;
    pin.transition_length = state.settings.automix_transition_length;

    ImGui::SeparatorText("Planner gates");
    const std::string gates = automix::format_planner_checklist(pin, plan);
    inspector_hint(gates.c_str());

    draw_analysis_block("Outgoing (A)", have_a ? &out_a : nullptr, have_a);
    draw_analysis_block("Incoming (B)", have_b ? &in_a : nullptr, have_b);

    ImGui::SeparatorText("Snapshot");
    if (ImGui::BeginChild("##automix_snapshot",
                          ImVec2(0, 70.0f * m.layout_scale), true))
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(snapshot.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
    }

    ImGui::SeparatorText("Recent AutoMix log");
    const std::vector<std::string> lines = automix::recent_log_lines(60);
    if (ImGui::BeginChild("##automix_ring",
                          ImVec2(0, 150.0f * m.layout_scale), true,
                          ImGuiWindowFlags_HorizontalScrollbar))
    {
        if (lines.empty())
            ImGui::TextColored(ui_c().text_muted, "No AutoMix events yet.");
        else
            for (const std::string &line : lines)
                ImGui::TextUnformatted(line.c_str());
        ImGui::EndChild();
    }
    ImGui::End();
}

void draw_autosync_inspector(AppState &state)
{
    if (!state.show_autosync_inspector)
        return;

    const inspector::AutosyncSnapshot snap = autosync::inspector_snapshot(state);
    const std::string line = inspector::format_autosync_snapshot(snap);
    const UiMetrics &m = ui_m();
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::SetNextWindowSize(ImVec2(820.0f * m.layout_scale, 580.0f * m.layout_scale),
                             ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Auto-Sync Inspector (F4)", &state.show_autosync_inspector,
                      ImGuiWindowFlags_NoCollapse))
    {
        ImGui::End();
        return;
    }

    ImGui::Text("Sync: %s   %d / %d synced   ONNX=%d   governor=%s",
                snap.enabled ? "On" : "Off", snap.synced, snap.total,
                snap.onnx_compiled ? 1 : 0, snap.governor_reason.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy snapshot"))
        ImGui::SetClipboardText(line.c_str());

    ImGui::SeparatorText("Scheduler");
    ImGui::Text("Busy: %s   job: %s   tier=%d   kind=%s   manual=%d auto=%d",
                snap.busy ? "yes" : "no",
                snap.track_id.empty() ? "-" : snap.track_id.c_str(), snap.tier,
                snap.kind == 1 ? "mix" : "align", snap.manual ? 1 : 0,
                snap.auto_started ? 1 : 0);
    ImGui::Text("Stage: %s   %d%%", snap.stage.empty() ? "-" : snap.stage.c_str(),
                snap.percent);
    if (snap.busy)
        ImGui::ProgressBar((float)std::clamp(snap.percent, 0, 100) / 100.0f,
                           ImVec2(0.0f, 0.0f), nullptr);
    if (snap.paused_one_hour)
        ImGui::Text("Pause 1h active: %.0fs remaining", snap.pause_remaining_sec);

    ImGui::SeparatorText("Governor");
    if (!snap.governor_reason.empty())
        ImGui::Text("Reason: %s", snap.governor_reason.c_str());
    if (snap.game_blocked || !snap.blocked_process.empty())
        ImGui::Text("Game/blocked process: %d (%s)",
                    snap.game_blocked ? 1 : 0, snap.blocked_process.c_str());
    ImGui::Text("CPU %.1f%%   GPU %.1f%%   idle %.0fs   VRAM %d / %d MB",
                snap.cpu_pct, snap.gpu_pct, snap.idle_sec, snap.free_vram_mb,
                snap.total_vram_mb);
    ImGui::Text("Battery %d   saver %d   system busy %d   other fullscreen %d",
                snap.on_battery ? 1 : 0, snap.battery_saver ? 1 : 0,
                snap.system_busy ? 1 : 0, snap.foreground_fullscreen ? 1 : 0);

    ImGui::SeparatorText("Queue");
    ImGui::Text("Total %zu (now %d / up next %d / backfill %d)",
                snap.queue_tracks.size(), snap.queue_now, snap.queue_upnext,
                snap.queue_backfill);
    if (ImGui::BeginChild("##autosync_queue",
                          ImVec2(0, 110.0f * m.layout_scale), true,
                          ImGuiWindowFlags_HorizontalScrollbar))
    {
        if (snap.queue_tracks.empty())
            ImGui::TextColored(ui_c().text_muted, "Scheduler queue is empty.");
        else
            for (const std::string &q : snap.queue_tracks)
                ImGui::TextUnformatted(q.c_str());
        ImGui::EndChild();
    }

    ImGui::SeparatorText("Helper / result");
    ImGui::Text("Helper: %s", snap.helper_path.empty() ? "-"
                                                       : snap.helper_path.c_str());
    ImGui::Text("EP %s   threads %d   device %d",
                snap.ep.empty() ? "-" : snap.ep.c_str(), snap.threads,
                snap.device_id);
    if (snap.has_result)
        ImGui::Text("Result: track %s   lines %d",
                    snap.result_track.empty() ? "-" : snap.result_track.c_str(),
                    snap.result_lines);
    if (!snap.last_error.empty())
        ImGui::TextColored(inspector_err_col(), "Error: %s (%s)",
                           snap.last_error.c_str(), snap.error_track.c_str());

    ImGui::SeparatorText("Snapshot");
    if (ImGui::BeginChild("##autosync_snapshot",
                          ImVec2(0, 86.0f * m.layout_scale), true))
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
    }
    ImGui::End();
}
