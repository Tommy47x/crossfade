#include "auto_sync.h"
#include "ui.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_theme.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace autosync
{
namespace
{
std::string stage_label(const std::string &stage)
{
    if (stage == "Separating vocals")
        return "Separating vocals...";
    if (stage == "Loading audio")
        return "Loading audio...";
    if (stage == "Aligning lyrics")
        return "Aligning lyrics...";
    if (stage == "Queued")
        return "Queued";
    if (stage == "Cached")
        return "Cached";
    if (stage == "Done")
        return "Done";
    if (stage.empty())
        return "Starting...";
    return stage + "...";
}
} // namespace

void draw_controls(AppState &state, const Track &track, const char *context)
{
    if (track.id.empty())
        return;
    const UiMetrics &m = ui_m();
    ImGui::PushID(context ? context : "auto_sync");
    const bool busy = is_busy_for(track.id);
    if (busy)
    {
        const std::string stage = progress_stage(track.id);
        const int pct = progress_percent(track.id);
        char line[128];
        if (stage == "Queued")
            std::snprintf(line, sizeof(line), "Queued");
        else
            std::snprintf(line, sizeof(line), "%s %d%%", stage_label(stage).c_str(), pct);
        ImGui::Dummy(ImVec2(0.0f, m.space_2));
        ImGui::TextColored(ui_c().text_dim, "%s", line);
        ImGui::SameLine(0.0f, m.space_2);
        const ImVec2 cpos = ImGui::GetCursorScreenPos();
        if (ui_pill_button("cancel", "Cancel", UiIcon::Close, cpos,
                           ImVec2(0.0f, 28.0f * m.layout_scale), false, 1.0f, true))
            cancel();
        if (stage != "Queued")
        {
            const float bar_h = std::max(2.0f, 3.0f * m.layout_scale);
            const float w = std::max(40.0f, ImGui::GetContentRegionAvail().x);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(w, bar_h));
            ImDrawList *dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, ImVec2(p.x + w, p.y + bar_h),
                              ui_overlay_u32(0.10f), bar_h * 0.5f);
            const float fill = std::clamp(pct / 100.0f, 0.0f, 1.0f);
            if (fill > 0.001f)
                dl->AddRectFilled(p, ImVec2(p.x + w * fill, p.y + bar_h),
                                  ui_accent_u32(0.88f), bar_h * 0.5f);
        }
        ImGui::Dummy(ImVec2(0.0f, m.space_2));
        ImGui::PopID();
        return;
    }

    const std::string err = error_for(track.id);
    if (!err.empty())
    {
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(80.0f, ImGui::GetContentRegionAvail().x));
        ImGui::TextColored(ui_c().accent_text, "%s", err.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }

    const bool compiled = onnx_compiled();
    const bool has_local = can_auto_sync(track);
    const bool have_result = has_result(track.id);
    const bool applied = is_applied(track.id);
    const bool enabled = compiled && has_local;
    const char *disabled = !compiled
                               ? "ONNX Runtime is not enabled in this build"
                               : (!has_local ? "Download track to auto-sync"
                                             : "Local offline processing");

    const ImVec2 base = ImGui::GetCursorScreenPos();
    float bx = base.x;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (have_result && (applied || was_cached_hit(track.id)))
    {
        const char *badge = applied ? (was_cached_hit(track.id) ? "Cached" : "Auto-synced")
                                   : "Cached";
        const float bh = 24.0f * m.layout_scale;
        const float bw = ui_meta_chip(dl, m, badge,
                                      ImVec2(bx, base.y + (m.control_h - bh) * 0.5f),
                                      true, 1.0f);
        bx += bw + m.space_2;
    }
    const bool force = have_result || applied;
    const char *btn_label = force ? "Re-sync" : "Auto-sync";
    if (ui_pill_button("sync", btn_label, UiIcon::Refresh, ImVec2(bx, base.y),
                       ImVec2(0.0f, m.control_h), false, 1.0f, enabled))
    {
        if (context && std::string(context) == "studio")
            start_for_studio(state, force);
        else
            start_for_track(state, track, force);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        std::string tip = std::string(disabled) +
                          "\nRuns locally with ONNX Runtime; no upload.";
        ImGui::SetTooltip("%s", tip.c_str());
    }
    float next_x = ImGui::GetItemRectMax().x + m.space_2;
    if (have_result && applied)
    {
        if (ui_pill_button("revert", "Revert", UiIcon::Close, ImVec2(next_x, base.y),
                           ImVec2(0.0f, m.control_h), false, 1.0f, true))
            revert(state);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Restore the previous lyrics");
    }
    ImGui::Dummy(ImVec2(0.0f, m.space_2));
    ImGui::PopID();
}

void draw_studio_line_editor(AppState &state)
{
    if (!state.studio_project_loaded || state.studio_beat.id.empty() ||
        !studio_result_matches(state.studio_beat.id))
        return;
    const int count = result_line_count();
    if (count <= 0)
        return;
    const UiMetrics &m = ui_m();
    ImGui::PushID("studio_auto_lines");
    const std::string meta = std::to_string(count) +
                             (count == 1 ? " line" : " lines");
    ui_section_header("Auto-synced lyrics", meta.c_str());
    const float avail_w = std::max(80.0f, ImGui::GetContentRegionAvail().x);
    const float list_h = std::min(210.0f * m.layout_scale,
                                  std::max(34.0f * m.layout_scale,
                                           (float)count * 30.0f * m.layout_scale + 8.0f));
    ImGui::BeginChild("##auto_sync_lines", ImVec2(avail_w, list_h),
                      ImGuiChildFlags_Borders);
    for (int i = 0; i < count; ++i)
    {
        ImGui::PushID(i);
        const std::string text = result_line_text(i);
        const float row_h = 28.0f * m.layout_scale;
        const float btn_w = 58.0f * m.layout_scale;
        const float room = std::max(40.0f, avail_w - btn_w * 2.0f - m.space_6);
        const std::string shown = ui_ellipsize(g_ui_fonts.body, 16.0f,
                                               text.empty() ? "\xE2\x80\x94" : text,
                                               room);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(shown.c_str());
        ImGui::SameLine();
        if (ImGui::Button("-50ms", ImVec2(btn_w, row_h)))
            nudge_result_line(state, i, -50);
        ImGui::SameLine(0.0f, m.space_1);
        if (ImGui::Button("+50ms", ImVec2(btn_w, row_h)))
            nudge_result_line(state, i, 50);
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Inspect and nudge individual auto-synced line offsets");
    ImGui::Dummy(ImVec2(0.0f, m.space_2));
    ImGui::PopID();
}

} // namespace autosync
