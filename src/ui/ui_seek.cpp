#include "ui_seek.h"

#include "ui.h"
#include "ui_icons.h"
#include "ui_theme.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

namespace
{
std::string format_clock(double seconds, bool with_hours)
{
    if (!std::isfinite(seconds) || seconds < 0.0)
        seconds = 0.0;
    const long long total = (long long)std::floor(seconds + 1e-4);
    const long long h = total / 3600;
    const long long m = (total % 3600) / 60;
    const long long s = total % 60;
    char buf[40];
    if (with_hours)
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", h, m, s);
    else
        std::snprintf(buf, sizeof(buf), "%lld:%02lld", total / 60, s);
    return std::string(buf);
}
} // namespace

float ui_seek_frac_for_x(float x, float bar_x, float bar_w)
{
    if (!(bar_w > 0.0f) || !std::isfinite(x) || !std::isfinite(bar_x))
        return 0.0f;
    return std::clamp((x - bar_x) / bar_w, 0.0f, 1.0f);
}

double ui_seek_time_for_x(float x, float bar_x, float bar_w, double duration)
{
    if (!(duration > 0.0) || !std::isfinite(duration))
        return 0.0;
    return (double)ui_seek_frac_for_x(x, bar_x, bar_w) * duration;
}

float ui_seek_x_for_time(double time, double duration, float bar_x, float bar_w)
{
    if (!(duration > 0.0) || !std::isfinite(duration) || !std::isfinite(time))
        return bar_x;
    const double t = std::clamp(time / duration, 0.0, 1.0);
    return bar_x + bar_w * (float)t;
}

std::string ui_seek_format_time(double seconds, double duration)
{
    (void)duration;
    if (!std::isfinite(seconds) || seconds < 0.0)
        seconds = 0.0;
    const long long total = (long long)std::floor(seconds + 1e-4);
    return format_clock(seconds, total >= 3600);
}

int ui_seek_chapter_index(const PlaybackTimeline &timeline, double time)
{
    if (!std::isfinite(time) || timeline.chapters.empty())
        return -1;
    int found = -1;
    for (int i = 0; i < (int)timeline.chapters.size(); ++i)
    {
        if (timeline.chapters[(size_t)i].time <= time + 1e-6)
            found = i;
        else
            break;
    }
    return found;
}

std::string current_chapter_title(const PlaybackTimeline &timeline, double playback_time)
{
    const int idx = ui_seek_chapter_index(timeline, playback_time);
    if (idx < 0 || idx >= (int)timeline.chapters.size())
        return std::string();
    return timeline.chapters[(size_t)idx].title;
}

SeekHoverInfo ui_seek_hover_info(const PlaybackTimeline &timeline, float mouse_x,
                                 float bar_x, float bar_w, double duration,
                                 bool dragging, double drag_time)
{
    SeekHoverInfo info;
    const bool have_dur = std::isfinite(duration) && duration > 0.0;
    if (dragging && have_dur && std::isfinite(drag_time))
    {
        info.frac = std::clamp((float)(drag_time / duration), 0.0f, 1.0f);
        info.time = std::clamp(drag_time, 0.0, duration);
    }
    else
    {
        info.frac = ui_seek_frac_for_x(mouse_x, bar_x, bar_w);
        info.time = have_dur ? (double)info.frac * duration : 0.0;
    }
    info.x = bar_x + bar_w * info.frac;
    info.time_label = ui_seek_format_time(info.time, duration);
    info.chapter_title = current_chapter_title(timeline, info.time);
    return info;
}

PlaybackTimeline ui_playback_timeline(const AppState &state, const MpvPlayer &player)
{
    PlaybackTimeline timeline = player.playback_timeline();
    if (!std::isfinite(timeline.duration) || timeline.duration <= 0.0)
    {
        const double cached = player.cached_duration();
        if (std::isfinite(cached) && cached > 0.0)
            timeline.duration = cached;
    }
    auto external = std::atomic_load(&state.playback_chapters);
    if (external && external->track_id == state.current_track_id &&
        !external->chapters.empty())
    {
        const double duration = timeline.duration;
        if (std::isfinite(duration) && duration > 0.0)
        {
            std::vector<ChapterMarker> filtered;
            filtered.reserve(external->chapters.size());
            for (const ChapterMarker &chapter : external->chapters)
            {
                if (!std::isfinite(chapter.time) || chapter.time < 0.0 ||
                    chapter.time >= duration)
                    continue;
                filtered.push_back(chapter);
            }
            std::sort(filtered.begin(), filtered.end(),
                      [](const ChapterMarker &a, const ChapterMarker &b) {
                          return a.time < b.time;
                      });
            if (!filtered.empty())
                timeline.chapters = std::move(filtered);
        }
    }
    return timeline;
}

void ui_seek_draw_buffered_ranges(ImDrawList *dl, const PlaybackTimeline &timeline,
                                  float bar_x, float center_y, float bar_w,
                                  float track_h, float alpha, float rounding)
{
    if (!dl || timeline.buffered_ranges.empty() || !(bar_w > 0.0f) ||
        !(track_h > 0.0f) || alpha <= 0.002f)
        return;
    const double duration = timeline.duration;
    if (!std::isfinite(duration) || duration <= 0.0)
        return;
    const float half = track_h * 0.5f;
    const float y0 = center_y - half;
    const float y1 = center_y + half;
    const ImU32 col = ui_with_alpha(IM_COL32(255, 255, 255, 255), 0.24f * alpha);
    for (const BufferedRange &r : timeline.buffered_ranges)
    {
        const double a = std::clamp(r.start / duration, 0.0, 1.0);
        const double b = std::clamp(r.end / duration, 0.0, 1.0);
        if (b <= a)
            continue;
        const float x0 = bar_x + bar_w * (float)a;
        const float x1 = bar_x + bar_w * (float)b;
        if (x1 - x0 < 0.5f)
            continue;
        const float rr = std::min(rounding, (x1 - x0) * 0.5f);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col, rr);
    }
}

void ui_seek_draw_chapter_markers(ImDrawList *dl, const PlaybackTimeline &timeline,
                                  float bar_x, float bar_w, double total_duration,
                                  float center_y, float track_h, float alpha,
                                  double current_time, double hover_time,
                                  bool show_hover, bool wavy_bar,
                                  const std::function<float(float)> &wave_y)
{
    if (!dl || !(bar_w > 0.0f) || !(track_h > 0.0f) || alpha <= 0.002f)
        return;
    const int n = (int)timeline.chapters.size();
    if (n == 0)
        return;
    const bool single_ok = n == 1 && timeline.chapters[0].time > 2.0;
    if (n < 2 && !single_ok)
        return;
    const double duration =
        (std::isfinite(total_duration) && total_duration > 0.0)
            ? total_duration
            : timeline.duration;
    if (!std::isfinite(duration) || duration <= 0.0)
        return;

    const UiMetrics &m = ui_m();
    const float scale = std::max(0.001f, m.layout_scale);
    const float edge_margin = 10.0f * scale;
    const float playhead_margin = 12.0f * scale;
    const float min_gap = (wavy_bar ? 14.0f : 10.0f) * scale;
    const int hover_idx = show_hover ? ui_seek_chapter_index(timeline, hover_time) : -1;
    const float playhead_x = ui_seek_x_for_time(current_time, duration, bar_x, bar_w);

    auto y_for_wave = [&](float x) -> float {
        if (wavy_bar && wave_y)
            return wave_y(x);
        return center_y;
    };

    // Gently highlight the hovered chapter's span so the user can see which
    // section of the mix they are pointing at.
    if (show_hover && hover_idx >= 0 && hover_idx < n)
    {
        const double start_t = timeline.chapters[(size_t)hover_idx].time;
        const double end_t = (hover_idx + 1 < n)
                                 ? timeline.chapters[(size_t)(hover_idx + 1)].time
                                 : duration;
        float x0 = ui_seek_x_for_time(start_t, duration, bar_x, bar_w);
        float x1 = ui_seek_x_for_time(end_t, duration, bar_x, bar_w);
        x0 = std::clamp(x0, bar_x, bar_x + bar_w);
        x1 = std::clamp(x1, x0, bar_x + bar_w);
        if (x1 - x0 > 0.5f)
        {
            if (wavy_bar)
            {
                const int segs = std::max(2, (int)std::ceil((x1 - x0) / (6.0f * scale)));
                dl->PathClear();
                for (int s = 0; s <= segs; ++s)
                {
                    const float t = (float)s / (float)segs;
                    const float x = x0 + (x1 - x0) * t;
                    dl->PathLineTo(ImVec2(x, y_for_wave(x)));
                }
                dl->PathStroke(ui_with_alpha(ui_overlay_u32(1.0f), 0.14f * alpha), 0,
                               std::max(2.0f * scale, track_h * 0.9f));
            }
            else
            {
                const float half = track_h * 0.5f;
                dl->AddRectFilled(ImVec2(x0, center_y - half),
                                  ImVec2(x1, center_y + half),
                                  ui_with_alpha(ui_overlay_u32(1.0f), 0.12f * alpha),
                                  std::min(track_h * 0.5f, 3.0f * scale));
            }
        }
    }

    // Flat bars stay completely clean at rest; only tiny internal notches
    // appear while hovering (strictly within the track height).
    if (!wavy_bar && !show_hover)
        return;

    float last_x = -1.0e9f;
    for (int i = 0; i < n; ++i)
    {
        const ChapterMarker &chapter = timeline.chapters[(size_t)i];
        if (!std::isfinite(chapter.time) || chapter.time <= 1.0 ||
            chapter.time <= 0.0 || chapter.time >= duration)
            continue;
        const float x = ui_seek_x_for_time(chapter.time, duration, bar_x, bar_w);
        if (x < bar_x + edge_margin || x > bar_x + bar_w - edge_margin)
            continue;
        if (std::fabs(x - playhead_x) <= playhead_margin)
            continue;
        if (x - last_x < min_gap)
            continue;
        last_x = x;

        const bool hovered = show_hover && i == hover_idx;
        const bool near_playhead = std::fabs(x - playhead_x) <= playhead_margin * 1.6f;
        const bool lit = hovered || near_playhead;

        if (wavy_bar)
        {
            // Tiny translucent dot riding the actual wave height. Staying very
            // quiet at rest keeps 20+ chapter mixes calm instead of a comb.
            const float y = y_for_wave(x);
            const float a = (lit ? 0.45f : (show_hover ? 0.36f : 0.20f)) * alpha;
            const float r = (lit ? 2.3f : 2.0f) * scale;
            dl->AddCircleFilled(ImVec2(x, y), r,
                                ui_with_alpha(ui_overlay_u32(1.0f), a), 12);
        }
        else
        {
            // Hover-only internal gap notch: never protrudes above/below the
            // flat bar, and skips crowded chapters (< 10 px apart).
            const float a = (lit ? 0.44f : 0.38f) * alpha;
            const float half = std::max(0.5f, track_h * 0.5f - 0.4f * scale);
            dl->AddLine(ImVec2(x, center_y - half), ImVec2(x, center_y + half),
                        ui_with_alpha(IM_COL32(0, 0, 0, 255), a),
                        1.6f * scale);
        }
    }
}

void ui_seek_draw_hover_indicator(ImDrawList *dl, float x, float center_y,
                                  float alpha)
{
    if (!dl || alpha <= 0.002f)
        return;
    const UiMetrics &m = ui_m();
    const float scale = std::max(0.001f, m.layout_scale);
    dl->AddCircleFilled(ImVec2(x, center_y), 2.1f * scale,
                        ui_with_alpha(ui_accent_text_u32(), 0.88f * alpha), 12);
}

void ui_seek_draw_tooltip(ImDrawList *dl, const PlaybackTimeline &timeline,
                          double hover_time, double duration, float hover_x,
                          float anchor_y, float alpha, const std::string &extra_label)
{
    if (!dl || alpha <= 0.002f || !std::isfinite(hover_time))
        return;
    const ImGuiIO &io = ImGui::GetIO();
    const UiMetrics &m = ui_m();
    const float scale = std::max(0.001f, m.layout_scale);
    const float fs = 12.0f * m.text_scale;
    const float fs2 = 11.5f * m.text_scale;
    const float line_h =
        g_ui_fonts.medium->CalcTextSizeA(fs, FLT_MAX, 0.0f, "Ag").y;
    const float line2_h =
        g_ui_fonts.body->CalcTextSizeA(fs2, FLT_MAX, 0.0f, "Ag").y;

    const std::string time_lbl = ui_seek_format_time(hover_time, duration);
    const std::string chapter = current_chapter_title(timeline, hover_time);
    const float max_text_w = std::min(340.0f * scale,
                                      std::max(120.0f * scale,
                                               io.DisplaySize.x - 36.0f * scale));
    const std::string chapter_draw =
        chapter.empty() ? std::string()
                        : ui_ellipsize(g_ui_fonts.medium, 12.0f, chapter, max_text_w);
    const std::string extra_draw =
        extra_label.empty() ? std::string()
                            : ui_ellipsize(g_ui_fonts.body, 11.5f, extra_label, max_text_w);

    const float time_w = g_ui_fonts.semibold->CalcTextSizeA(
                             fs, FLT_MAX, 0.0f, time_lbl.c_str())
                             .x;
    const float pad_x = 10.0f * scale;
    const float pad_y = 6.0f * scale;
    const float icon_sz = 10.5f * scale;
    const float icon_gap = 5.0f * scale;
    const float sep_gap = 8.0f * scale;
    float row1_w = time_w;
    float chapter_w = 0.0f;
    if (!chapter_draw.empty())
    {
        chapter_w = g_ui_fonts.medium->CalcTextSizeA(
                        fs, FLT_MAX, 0.0f, chapter_draw.c_str())
                        .x;
        row1_w += sep_gap + icon_sz + icon_gap + chapter_w;
    }
    const float extra_w = extra_draw.empty()
                              ? 0.0f
                              : g_ui_fonts.body->CalcTextSizeA(
                                    fs2, FLT_MAX, 0.0f, extra_draw.c_str())
                                    .x;
    const float content_w = std::max(row1_w, extra_w);
    const float w = content_w + pad_x * 2.0f;
    const float h = pad_y * 2.0f + line_h +
                    (extra_draw.empty() ? 0.0f : 3.0f * scale + line2_h);
    const float margin = 6.0f * scale;
    float x = hover_x - w * 0.5f;
    const float max_x = std::max(margin, io.DisplaySize.x - margin - w);
    x = std::clamp(x, margin, max_x);
    float y = anchor_y - h - 9.0f * scale;
    y = std::max(y, margin);
    y = std::min(y, std::max(margin, io.DisplaySize.y - margin - h));
    const ImVec2 p0(x, y);
    const ImVec2 p1(x + w, y + h);
    const float rounding = 9.0f * scale;

    // Soft shadow + compact dark body.
    dl->AddRectFilled(ImVec2(p0.x, p0.y + 2.0f * scale),
                      ImVec2(p1.x, p1.y + 3.5f * scale),
                      ui_with_alpha(IM_COL32(0, 0, 0, 255), 0.28f * alpha),
                      rounding);
    dl->AddRectFilled(p0, p1,
                      ui_with_alpha(IM_COL32(19, 20, 25, 242), alpha), rounding);
    dl->AddRect(p0, p1,
                ui_with_alpha(IM_COL32(255, 255, 255, 255), 0.14f * alpha),
                rounding, 0, 1.0f);

    const float tx = p0.x + pad_x;
    const float ty = p0.y + pad_y;
    dl->AddText(g_ui_fonts.semibold, fs, ImVec2(tx, ty),
                ui_with_alpha(IM_COL32(255, 255, 255, 255), 0.96f * alpha),
                time_lbl.c_str());
    if (!chapter_draw.empty())
    {
        const float cx = tx + time_w + sep_gap;
        const ImVec2 ic(cx + icon_sz * 0.5f, ty + line_h * 0.5f);
        ui_draw_icon(dl, UiIcon::Bookmark, ic, icon_sz,
                     ui_with_alpha(IM_COL32(255, 255, 255, 255), 0.72f * alpha),
                     1.3f);
        dl->AddText(g_ui_fonts.medium, fs,
                    ImVec2(cx + icon_sz + icon_gap, ty),
                    ui_with_alpha(IM_COL32(212, 214, 224, 255), 0.95f * alpha),
                    chapter_draw.c_str());
    }
    if (!extra_draw.empty())
    {
        dl->AddText(g_ui_fonts.body, fs2,
                    ImVec2(tx, ty + line_h + 3.0f * scale),
                    ui_with_alpha(IM_COL32(188, 190, 202, 255), 0.95f * alpha),
                    extra_draw.c_str());
    }
}
