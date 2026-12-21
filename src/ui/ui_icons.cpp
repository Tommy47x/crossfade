#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_theme.h"

#include <cmath>

namespace
{
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

inline ImVec2 p(ImVec2 c, float s, float x, float y)
{
    return ImVec2(c.x + x * s, c.y + y * s);
}

void stroke_line(ImDrawList *dl, ImVec2 c, float s,
                 float x0, float y0, float x1, float y1,
                 ImU32 col, float t)
{
    dl->AddLine(p(c, s, x0, y0), p(c, s, x1, y1), col, t);
}

void stroke_poly(ImDrawList *dl, ImVec2 c, float s,
                 const float (*pts)[2], int count, bool closed,
                 ImU32 col, float t)
{
    dl->PathClear();
    for (int i = 0; i < count; ++i)
        dl->PathLineTo(p(c, s, pts[i][0], pts[i][1]));
    dl->PathStroke(col, closed ? ImDrawFlags_Closed : 0, t);
}

void path_arc(ImDrawList *dl, ImVec2 c, float s,
              float cx, float cy, float r,
              float a0, float a1, int segs = 10)
{
    dl->PathArcTo(p(c, s, cx, cy), r * s, a0, a1, segs);
}

void stroke_arc(ImDrawList *dl, ImVec2 c, float s,
                float cx, float cy, float r,
                float a0, float a1, ImU32 col, float t, int segs = 14)
{
    dl->PathClear();
    dl->PathArcTo(p(c, s, cx, cy), r * s, a0, a1, segs);
    dl->PathStroke(col, 0, t);
}

// Open 90-degree chevron arrowhead whose tip sits at (tip_x, tip_y).
// (dx, dy) is the unit vector pointing FROM the tip back along the shaft.
void stroke_chevron_at(ImDrawList *dl, ImVec2 c, float s,
                       float tip_x, float tip_y,
                       float dx, float dy, float size,
                       ImU32 col, float t)
{
    const float pts[3][2] = {
        {tip_x + (dx - dy) * size, tip_y + (dy + dx) * size},
        {tip_x, tip_y},
        {tip_x + (dx + dy) * size, tip_y + (dy - dx) * size},
    };
    stroke_poly(dl, c, s, pts, 3, false, col, t);
}

// Appends cubic Bezier samples to the active path, skipping u = 0 to avoid
// duplicate vertices when chaining segments.
void path_cubic(ImDrawList *dl, ImVec2 c, float s,
                float x0, float y0, float x1, float y1,
                float x2, float y2, float x3, float y3,
                int segs = 14, bool include_end = true)
{
    const int last = include_end ? segs : (segs - 1);
    for (int i = 1; i <= last; ++i)
    {
        const float u = (float)i / (float)segs;
        const float inv = 1.0f - u;
        const float b0 = inv * inv * inv;
        const float b1 = 3.0f * inv * inv * u;
        const float b2 = 3.0f * inv * u * u;
        const float b3 = u * u * u;
        dl->PathLineTo(p(c, s,
                         b0 * x0 + b1 * x1 + b2 * x2 + b3 * x3,
                         b0 * y0 + b1 * y1 + b2 * y2 + b3 * y3));
    }
}
} // namespace

void ui_draw_icon(ImDrawList *dl, UiIcon icon, ImVec2 c, float s, ImU32 col, float thick, float rotation)
{
    const float t = (thick > 0.0f) ? thick : clampf(s * 0.096f, 1.25f, 2.2f);
    switch (icon)
    {
    case UiIcon::Home:
    {
        // Single closed outline with an open doorway arch (no overlapping joints).
        const float pts[][2] = {
            {-0.11f, 0.36f},
            {-0.34f, 0.36f},
            {-0.34f, -0.04f},
            {0.00f, -0.36f},
            {0.34f, -0.04f},
            {0.34f, 0.36f},
            {0.11f, 0.36f},
            {0.11f, 0.08f},
            {-0.11f, 0.08f},
        };
        stroke_poly(dl, c, s, pts, 9, true, col, t);
        break;
    }
    case UiIcon::Radio:
        // Symmetric broadcast waves around a center dot.
        dl->AddCircleFilled(c, s * 0.065f, col, 12);
        stroke_arc(dl, c, s, 0.0f, 0.0f, 0.21f, -0.78f, 0.78f, col, t, 12);
        stroke_arc(dl, c, s, 0.0f, 0.0f, 0.21f, kPi - 0.78f, kPi + 0.78f, col, t, 12);
        stroke_arc(dl, c, s, 0.0f, 0.0f, 0.37f, -0.86f, 0.86f, col, t, 16);
        stroke_arc(dl, c, s, 0.0f, 0.0f, 0.37f, kPi - 0.86f, kPi + 0.86f, col, t, 16);
        break;
    case UiIcon::Heart:
        dl->PathClear();
        dl->PathLineTo(p(c, s, 0.0f, 0.36f));
        path_cubic(dl, c, s, 0.0f, 0.36f, -0.46f, 0.06f, -0.48f, -0.32f, -0.20f, -0.32f);
        path_cubic(dl, c, s, -0.20f, -0.32f, -0.07f, -0.32f, 0.0f, -0.23f, 0.0f, -0.15f);
        path_cubic(dl, c, s, 0.0f, -0.15f, 0.0f, -0.23f, 0.07f, -0.32f, 0.20f, -0.32f);
        path_cubic(dl, c, s, 0.20f, -0.32f, 0.48f, -0.32f, 0.46f, 0.06f, 0.0f, 0.36f, 14, false);
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        break;
    case UiIcon::Album:
        dl->AddRect(p(c, s, -0.36f, -0.36f), p(c, s, 0.36f, 0.36f), col, s * 0.08f, 0, t);
        dl->AddCircle(c, s * 0.21f, col, 24, t);
        dl->AddCircleFilled(c, s * 0.055f, col, 12);
        break;
    case UiIcon::Artist:
        dl->AddCircle(p(c, s, 0.0f, -0.15f), s * 0.17f, col, 20, t);
        stroke_arc(dl, c, s, 0.0f, 0.40f, 0.29f, kPi + 0.14f, kTwoPi - 0.14f, col, t, 18);
        break;
    case UiIcon::Playlist:
        stroke_line(dl, c, s, -0.38f, -0.24f, 0.10f, -0.24f, col, t);
        stroke_line(dl, c, s, -0.38f, 0.00f, 0.10f, 0.00f, col, t);
        stroke_line(dl, c, s, -0.38f, 0.24f, -0.04f, 0.24f, col, t);
        dl->AddCircleFilled(p(c, s, 0.18f, 0.24f), s * 0.09f, col, 12);
        {
            const float note[][2] = {
                {0.24f, 0.24f},
                {0.24f, -0.32f},
                {0.39f, -0.20f},
            };
            stroke_poly(dl, c, s, note, 3, false, col, t);
        }
        break;
    case UiIcon::Folder:
    {
        // Folder silhouette with a raised tab: single closed outline with
        // the same ±0.36 optical box and uniform stroke as the other icons.
        const float pts[][2] = {
            {-0.36f, -0.26f},
            {-0.13f, -0.26f},
            {-0.04f, -0.15f},
            {0.36f, -0.15f},
            {0.36f, 0.28f},
            {-0.36f, 0.28f},
        };
        stroke_poly(dl, c, s, pts, 6, true, col, t);
        break;
    }
    case UiIcon::Download:
        stroke_line(dl, c, s, 0.0f, -0.36f, 0.0f, 0.12f, col, t);
        stroke_chevron_at(dl, c, s, 0.0f, 0.14f, 0.0f, -1.0f, 0.19f, col, t);
        dl->PathClear();
        dl->PathLineTo(p(c, s, -0.36f, 0.18f));
        path_arc(dl, c, s, -0.28f, 0.28f, 0.08f, kPi, kPi * 0.5f, 6);
        path_arc(dl, c, s, 0.28f, 0.28f, 0.08f, kPi * 0.5f, 0.0f, 6);
        dl->PathLineTo(p(c, s, 0.36f, 0.18f));
        dl->PathStroke(col, 0, t);
        break;
    case UiIcon::History:
        dl->AddCircle(c, s * 0.37f, col, 28, t);
        {
            const float hands[][2] = {
                {0.0f, -0.22f},
                {0.0f, 0.0f},
                {0.16f, 0.09f},
            };
            stroke_poly(dl, c, s, hands, 3, false, col, t);
        }
        break;
    case UiIcon::Stats:
        stroke_line(dl, c, s, -0.36f, 0.34f, 0.36f, 0.34f, col, t);
        stroke_line(dl, c, s, -0.24f, 0.34f, -0.24f, 0.04f, col, t);
        stroke_line(dl, c, s, 0.00f, 0.34f, 0.00f, -0.32f, col, t);
        stroke_line(dl, c, s, 0.24f, 0.34f, 0.24f, -0.14f, col, t);
        break;
    case UiIcon::Settings:
    {
        // Closed 6-tooth gear profile (stays crisp at 14-20 px).
        const int teeth = 6;
        const float r0 = 0.29f;
        const float r1 = 0.41f;
        const float w0 = 0.19f;
        const float w1 = 0.135f;
        dl->PathClear();
        for (int i = 0; i < teeth; ++i)
        {
            const float a = (float)i * (kTwoPi / (float)teeth) - kPi * 0.5f;
            dl->PathLineTo(p(c, s, cosf(a - w0) * r0, sinf(a - w0) * r0));
            dl->PathLineTo(p(c, s, cosf(a - w1) * r1, sinf(a - w1) * r1));
            dl->PathLineTo(p(c, s, cosf(a + w1) * r1, sinf(a + w1) * r1));
            dl->PathLineTo(p(c, s, cosf(a + w0) * r0, sinf(a + w0) * r0));
        }
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        dl->AddCircle(c, s * 0.12f, col, 20, t);
        break;
    }
    case UiIcon::Search:
        dl->AddCircle(p(c, s, -0.07f, -0.07f), s * 0.27f, col, 24, t);
        stroke_line(dl, c, s, 0.121f, 0.121f, 0.36f, 0.36f, col, t);
        break;
    case UiIcon::Close:
        stroke_line(dl, c, s, -0.26f, -0.26f, 0.26f, 0.26f, col, t);
        stroke_line(dl, c, s, 0.26f, -0.26f, -0.26f, 0.26f, col, t);
        break;
    case UiIcon::ChevronLeft:
    {
        const float pts[][2] = {{0.12f, -0.26f}, {-0.14f, 0.0f}, {0.12f, 0.26f}};
        stroke_poly(dl, c, s, pts, 3, false, col, t);
        break;
    }
    case UiIcon::ChevronRight:
    {
        const float pts[][2] = {{-0.12f, -0.26f}, {0.14f, 0.0f}, {-0.12f, 0.26f}};
        stroke_poly(dl, c, s, pts, 3, false, col, t);
        break;
    }
    case UiIcon::SidebarToggle:
    {
        // Rounded panel with a vertical split line on the left.
        dl->AddRect(p(c, s, -0.36f, -0.29f), p(c, s, 0.36f, 0.29f), col,
                    s * 0.075f, 0, t);
        stroke_line(dl, c, s, -0.12f, -0.29f, -0.12f, 0.29f, col, t);
        break;
    }
    case UiIcon::ChevronUp:
    {
        const float pts[][2] = {{-0.26f, 0.12f}, {0.0f, -0.14f}, {0.26f, 0.12f}};
        stroke_poly(dl, c, s, pts, 3, false, col, t);
        break;
    }
    case UiIcon::ChevronDown:
    {
        const float pts[][2] = {{-0.26f, -0.12f}, {0.0f, 0.14f}, {0.26f, -0.12f}};
        stroke_poly(dl, c, s, pts, 3, false, col, t);
        break;
    }
    case UiIcon::Plus:
        stroke_line(dl, c, s, -0.32f, 0.0f, 0.32f, 0.0f, col, t);
        stroke_line(dl, c, s, 0.0f, -0.32f, 0.0f, 0.32f, col, t);
        break;
    case UiIcon::Play:
    {
        const float pts[][2] = {{-0.22f, -0.32f}, {0.34f, 0.0f}, {-0.22f, 0.32f}};
        stroke_poly(dl, c, s, pts, 3, true, col, t);
        break;
    }
    case UiIcon::Pause:
        dl->AddRect(p(c, s, -0.28f, -0.32f), p(c, s, -0.08f, 0.32f), col, s * 0.045f, 0, t);
        dl->AddRect(p(c, s, 0.08f, -0.32f), p(c, s, 0.28f, 0.32f), col, s * 0.045f, 0, t);
        break;
    case UiIcon::Prev:
    {
        stroke_line(dl, c, s, -0.32f, -0.28f, -0.32f, 0.28f, col, t);
        const float pts[][2] = {{0.32f, -0.28f}, {-0.14f, 0.0f}, {0.32f, 0.28f}};
        stroke_poly(dl, c, s, pts, 3, true, col, t);
        break;
    }
    case UiIcon::Next:
    {
        const float pts[][2] = {{-0.32f, -0.28f}, {0.14f, 0.0f}, {-0.32f, 0.28f}};
        stroke_poly(dl, c, s, pts, 3, true, col, t);
        stroke_line(dl, c, s, 0.32f, -0.28f, 0.32f, 0.28f, col, t);
        break;
    }
    case UiIcon::MoveTop:
    {
        // Move-to-top / play-next: top bar over an upward arrow, same ±0.36
        // optical box and stroke weight as the transport icons.
        stroke_line(dl, c, s, -0.30f, -0.28f, 0.30f, -0.28f, col, t);
        stroke_line(dl, c, s, 0.0f, 0.34f, 0.0f, -0.04f, col, t);
        stroke_chevron_at(dl, c, s, 0.0f, -0.06f, 0.0f, 1.0f, 0.17f, col, t);
        break;
    }
    case UiIcon::Ban:
        dl->AddCircle(c, s * 0.35f, col, 28, t);
        stroke_line(dl, c, s, -0.245f, -0.245f, 0.245f, 0.245f, col, t);
        break;
    case UiIcon::Trash:
        // Minimal bin: lid + handle + tapered body with two inset ribs.
        stroke_line(dl, c, s, -0.34f, -0.24f, 0.34f, -0.24f, col, t);
        stroke_line(dl, c, s, -0.12f, -0.24f, -0.12f, -0.34f, col, t);
        stroke_line(dl, c, s, 0.12f, -0.24f, 0.12f, -0.34f, col, t);
        stroke_line(dl, c, s, -0.12f, -0.34f, 0.12f, -0.34f, col, t);
        {
            const float body[][2] = {
                {-0.25f, -0.15f}, {-0.19f, 0.34f}, {0.19f, 0.34f}, {0.25f, -0.15f},
            };
            stroke_poly(dl, c, s, body, 4, false, col, t);
        }
        stroke_line(dl, c, s, -0.075f, -0.03f, -0.075f, 0.20f, col, t);
        stroke_line(dl, c, s, 0.075f, -0.03f, 0.075f, 0.20f, col, t);
        break;
    case UiIcon::Bookmark:
    {
        const float pts[][2] = {
            {-0.24f, -0.34f}, {0.24f, -0.34f}, {0.24f, 0.36f},
            {0.0f, 0.14f}, {-0.24f, 0.36f},
        };
        stroke_poly(dl, c, s, pts, 5, true, col, t);
        break;
    }
    case UiIcon::More:
        dl->AddCircleFilled(p(c, s, 0.0f, -0.26f), s * 0.068f, col, 12);
        dl->AddCircleFilled(c, s * 0.068f, col, 12);
        dl->AddCircleFilled(p(c, s, 0.0f, 0.26f), s * 0.068f, col, 12);
        break;
    case UiIcon::Volume:
    {
        const float speaker[][2] = {
            {-0.38f, -0.14f},
            {-0.22f, -0.14f},
            {-0.04f, -0.32f},
            {-0.04f, 0.32f},
            {-0.22f, 0.14f},
            {-0.38f, 0.14f},
        };
        stroke_poly(dl, c, s, speaker, 6, true, col, t);
        stroke_arc(dl, c, s, 0.02f, 0.0f, 0.17f, -0.82f, 0.82f, col, t, 12);
        stroke_arc(dl, c, s, 0.02f, 0.0f, 0.33f, -0.85f, 0.85f, col, t, 14);
        break;
    }
    case UiIcon::Lyrics:
        // Single closed speech bubble with integrated tail + two lyric lines.
        dl->PathClear();
        dl->PathLineTo(p(c, s, -0.36f, 0.36f));
        dl->PathLineTo(p(c, s, -0.18f, 0.22f));
        path_arc(dl, c, s, 0.28f, 0.14f, 0.08f, kPi * 0.5f, 0.0f, 6);
        path_arc(dl, c, s, 0.28f, -0.26f, 0.08f, 0.0f, -kPi * 0.5f, 6);
        path_arc(dl, c, s, -0.28f, -0.26f, 0.08f, -kPi * 0.5f, -kPi, 6);
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        stroke_line(dl, c, s, -0.18f, -0.14f, 0.18f, -0.14f, col, t);
        stroke_line(dl, c, s, -0.18f, 0.03f, 0.06f, 0.03f, col, t);
        break;
    case UiIcon::Equalizer:
    {
        // Three vertical fader sliders (distinct from Stats bar chart).
        const float kr = 0.085f;
        const float sliders[3][2] = {
            {-0.30f, 0.12f},
            {0.00f, -0.14f},
            {0.30f, 0.06f},
        };
        for (const auto &sl : sliders)
        {
            stroke_line(dl, c, s, sl[0], -0.34f, sl[0], sl[1] - kr, col, t);
            stroke_line(dl, c, s, sl[0], sl[1] + kr, sl[0], 0.34f, col, t);
            dl->AddCircleFilled(p(c, s, sl[0], sl[1]), s * kr, col, 12);
        }
        break;
    }
    case UiIcon::Shuffle:
    {
        // Over-stroke (top-left -> bottom-right).
        const float over[][2] = {
            {-0.38f, -0.22f}, {-0.16f, -0.22f}, {0.16f, 0.22f}, {0.38f, 0.22f},
        };
        stroke_poly(dl, c, s, over, 4, false, col, t);
        // Under-stroke split symmetrically around the (0, 0) crossing.
        const float under_a[][2] = {
            {-0.38f, 0.22f}, {-0.16f, 0.22f}, {-0.072f, 0.099f},
        };
        const float under_b[][2] = {
            {0.072f, -0.099f}, {0.16f, -0.22f}, {0.38f, -0.22f},
        };
        stroke_poly(dl, c, s, under_a, 3, false, col, t);
        stroke_poly(dl, c, s, under_b, 3, false, col, t);
        stroke_chevron_at(dl, c, s, 0.38f, -0.22f, -1.0f, 0.0f, 0.12f, col, t);
        stroke_chevron_at(dl, c, s, 0.38f, 0.22f, -1.0f, 0.0f, 0.12f, col, t);
        break;
    }
    case UiIcon::Repeat:
    case UiIcon::RepeatOne:
        // Top arrow (left -> right).
        dl->PathClear();
        dl->PathLineTo(p(c, s, -0.36f, -0.04f));
        path_arc(dl, c, s, -0.22f, -0.12f, 0.14f, kPi, kPi * 1.5f, 8);
        dl->PathLineTo(p(c, s, 0.36f, -0.26f));
        dl->PathStroke(col, 0, t);
        stroke_chevron_at(dl, c, s, 0.36f, -0.26f, -1.0f, 0.0f, 0.12f, col, t);

        // Bottom arrow (right -> left).
        dl->PathClear();
        dl->PathLineTo(p(c, s, 0.36f, 0.04f));
        path_arc(dl, c, s, 0.22f, 0.12f, 0.14f, 0.0f, kPi * 0.5f, 8);
        dl->PathLineTo(p(c, s, -0.36f, 0.26f));
        dl->PathStroke(col, 0, t);
        stroke_chevron_at(dl, c, s, -0.36f, 0.26f, 1.0f, 0.0f, 0.12f, col, t);

        if (icon == UiIcon::RepeatOne)
        {
            const float one[][2] = {
                {-0.055f, -0.04f},
                {0.015f, -0.10f},
                {0.015f, 0.10f},
            };
            stroke_poly(dl, c, s, one, 3, false, col, t);
        }
        break;
    case UiIcon::Queue:
        stroke_line(dl, c, s, -0.38f, -0.24f, 0.12f, -0.24f, col, t);
        stroke_line(dl, c, s, -0.38f, 0.00f, 0.12f, 0.00f, col, t);
        stroke_line(dl, c, s, -0.38f, 0.24f, -0.06f, 0.24f, col, t);
        dl->AddTriangleFilled(p(c, s, 0.16f, 0.12f), p(c, s, 0.16f, 0.36f), p(c, s, 0.38f, 0.24f), col);
        break;
    case UiIcon::QueueAdd:
        // Add-to-queue: stacked lines with a crisp plus badge. Deliberately
        // distinct from both Playlist (note) and Queue (bottom-bar play list).
        stroke_line(dl, c, s, -0.36f, -0.26f, 0.12f, -0.26f, col, t);
        stroke_line(dl, c, s, -0.36f, 0.02f, 0.12f, 0.02f, col, t);
        stroke_line(dl, c, s, -0.36f, 0.30f, -0.10f, 0.30f, col, t);
        stroke_line(dl, c, s, 0.04f, 0.16f, 0.36f, 0.16f, col, t);
        stroke_line(dl, c, s, 0.20f, 0.00f, 0.20f, 0.32f, col, t);
        break;
    case UiIcon::Check:
    {
        const float pts[][2] = {{-0.34f, 0.02f}, {-0.10f, 0.26f}, {0.34f, -0.24f}};
        stroke_poly(dl, c, s, pts, 3, false, col, t);
        break;
    }
    case UiIcon::Refresh:
    {
        // Circular arc with matching open chevron arrowhead; `rotation` spins it.
        const float r = 0.31f;
        const float a0 = 0.35f + rotation;
        const float a1 = a0 + 5.10f;
        stroke_arc(dl, c, s, 0.0f, 0.0f, r, a0, a1, col, t, 26);

        const float tip_x = cosf(a1) * r;
        const float tip_y = sinf(a1) * r;
        const float back_a = a1 - kPi * 0.5f - 0.18f;
        stroke_chevron_at(dl, c, s, tip_x, tip_y, cosf(back_a), sinf(back_a), 0.105f, col, t);
        break;
    }
    case UiIcon::Sun:
        dl->AddCircle(c, s * 0.16f, col, 20, t);
        for (int i = 0; i < 8; ++i)
        {
            const float a = (float)i * (kPi * 0.25f) + rotation;
            const float cs = cosf(a), sn = sinf(a);
            stroke_line(dl, c, s, cs * 0.27f, sn * 0.27f, cs * 0.38f, sn * 0.38f, col, t);
        }
        break;
    case UiIcon::Moon:
    {
        // True transparent crescent path (no background-color cutout).
        const float ang_gap = -kPi * 0.25f + rotation;
        const float cg = cosf(ang_gap), sg = sinf(ang_gap);
        const float ocx = cg * 0.05f, ocy = sg * 0.05f;
        const float r_out = 0.34f;
        const float half_span = 1.15f;
        const float d_in = 0.25f;
        const float icx = ocx + cg * d_in, icy = ocy + sg * d_in;
        const float dx_rel = d_in - r_out * cosf(half_span);
        const float dy_rel = r_out * sinf(half_span);
        const float r_in = sqrtf(dx_rel * dx_rel + dy_rel * dy_rel);
        const float phi = atan2f(dy_rel, dx_rel);

        dl->PathClear();
        const int out_segs = 20;
        const float oa0 = ang_gap + half_span;
        const float oa1 = ang_gap + kTwoPi - half_span;
        for (int i = 0; i <= out_segs; ++i)
        {
            const float a = oa0 + (oa1 - oa0) * (float)i / (float)out_segs;
            dl->PathLineTo(p(c, s, ocx + cosf(a) * r_out, ocy + sinf(a) * r_out));
        }
        const int in_segs = 14;
        const float ia0 = ang_gap + kPi + phi;
        const float ia1 = ang_gap + kPi - phi;
        for (int i = 1; i < in_segs; ++i)
        {
            const float a = ia0 + (ia1 - ia0) * (float)i / (float)in_segs;
            dl->PathLineTo(p(c, s, icx + cosf(a) * r_in, icy + sinf(a) * r_in));
        }
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        break;
    }
    case UiIcon::Podcast:
        // Pill microphone capsule, cradle, stem, base.
        dl->AddRect(p(c, s, -0.12f, -0.36f), p(c, s, 0.12f, 0.04f), col, s * 0.12f, 0, t);
        stroke_arc(dl, c, s, 0.0f, -0.06f, 0.24f, 0.0f, kPi, col, t, 18);
        stroke_line(dl, c, s, 0.0f, 0.18f, 0.0f, 0.34f, col, t);
        stroke_line(dl, c, s, -0.16f, 0.34f, 0.16f, 0.34f, col, t);
        break;
    case UiIcon::Qr:
    {
        const float r = s * 0.045f;
        dl->AddRect(p(c, s, -0.36f, -0.36f), p(c, s, -0.07f, -0.07f), col, r, 0, t);
        dl->AddRect(p(c, s, 0.07f, -0.36f), p(c, s, 0.36f, -0.07f), col, r, 0, t);
        dl->AddRect(p(c, s, -0.36f, 0.07f), p(c, s, -0.07f, 0.36f), col, r, 0, t);
        dl->AddRectFilled(p(c, s, 0.08f, 0.08f), p(c, s, 0.19f, 0.19f), col, s * 0.02f);
        const float corner[][2] = {{0.10f, 0.36f}, {0.36f, 0.36f}, {0.36f, 0.10f}};
        stroke_poly(dl, c, s, corner, 3, false, col, t);
        break;
    }
    case UiIcon::Party:
    {
        // Four-point sparkle + small accent cross (distinct from Sun).
        const float star[][2] = {
            {-0.06f, -0.24f},
            {0.032f, -0.032f},
            {0.24f, 0.06f},
            {0.032f, 0.152f},
            {-0.06f, 0.36f},
            {-0.152f, 0.152f},
            {-0.36f, 0.06f},
            {-0.152f, -0.032f},
        };
        stroke_poly(dl, c, s, star, 8, true, col, t);
        stroke_line(dl, c, s, 0.14f, -0.24f, 0.34f, -0.24f, col, t);
        stroke_line(dl, c, s, 0.24f, -0.34f, 0.24f, -0.14f, col, t);
        break;
    }
    case UiIcon::Video:
        dl->AddRect(p(c, s, -0.38f, -0.26f), p(c, s, 0.38f, 0.26f), col, s * 0.09f, 0, t);
        dl->AddTriangleFilled(p(c, s, -0.08f, -0.12f), p(c, s, -0.08f, 0.12f), p(c, s, 0.14f, 0.0f), col);
        break;
    case UiIcon::Pencil:
    case UiIcon::Studio:
    {
        const float body[][2] = {
            {-0.34f, 0.34f},
            {-0.30f, 0.14f},
            {0.16f, -0.32f},
            {0.32f, -0.16f},
            {-0.14f, 0.30f},
        };
        stroke_poly(dl, c, s, body, 5, true, col, t);
        stroke_line(dl, c, s, -0.30f, 0.14f, -0.14f, 0.30f, col, t);
        break;
    }
    case UiIcon::Expand:
    {
        const float tl[][2] = {{-0.36f, -0.16f}, {-0.36f, -0.36f}, {-0.16f, -0.36f}};
        const float tr[][2] = {{0.16f, -0.36f}, {0.36f, -0.36f}, {0.36f, -0.16f}};
        const float br[][2] = {{0.36f, 0.16f}, {0.36f, 0.36f}, {0.16f, 0.36f}};
        const float bl[][2] = {{-0.16f, 0.36f}, {-0.36f, 0.36f}, {-0.36f, 0.16f}};
        stroke_poly(dl, c, s, tl, 3, false, col, t);
        stroke_poly(dl, c, s, tr, 3, false, col, t);
        stroke_poly(dl, c, s, br, 3, false, col, t);
        stroke_poly(dl, c, s, bl, 3, false, col, t);
        break;
    }
    case UiIcon::Copy:
        dl->AddRect(p(c, s, -0.36f, -0.36f), p(c, s, 0.12f, 0.12f), col, s * 0.075f, 0, t);
        dl->PathClear();
        dl->PathLineTo(p(c, s, 0.22f, -0.12f));
        path_arc(dl, c, s, 0.285f, -0.045f, 0.075f, -kPi * 0.5f, 0.0f, 6);
        path_arc(dl, c, s, 0.285f, 0.285f, 0.075f, 0.0f, kPi * 0.5f, 6);
        path_arc(dl, c, s, -0.045f, 0.285f, 0.075f, kPi * 0.5f, kPi, 6);
        dl->PathLineTo(p(c, s, -0.12f, 0.22f));
        dl->PathStroke(col, 0, t);
        break;
    case UiIcon::CloudUp:
        // Open-bottom cloud outline framing the upward arrow.
        dl->PathClear();
        dl->PathLineTo(p(c, s, -0.20f, 0.16f));
        path_arc(dl, c, s, -0.25f, 0.02f, 0.14f, kPi * 0.5f, kPi * 1.48f, 10);
        path_arc(dl, c, s, -0.04f, -0.09f, 0.22f, 3.278f, 6.08f, 14);
        path_arc(dl, c, s, 0.22f, 0.01f, 0.15f, 4.42f, kPi * 2.5f, 10);
        dl->PathLineTo(p(c, s, 0.20f, 0.16f));
        dl->PathStroke(col, 0, t);
        stroke_line(dl, c, s, 0.0f, 0.34f, 0.0f, 0.00f, col, t);
        stroke_chevron_at(dl, c, s, 0.0f, -0.02f, 0.0f, 1.0f, 0.11f, col, t);
        break;
    case UiIcon::Info:
        dl->AddCircle(c, s * 0.37f, col, 28, t);
        dl->AddCircleFilled(p(c, s, 0.0f, -0.17f), s * 0.055f, col, 12);
        stroke_line(dl, c, s, 0.0f, 0.00f, 0.0f, 0.20f, col, t);
        break;
    }
}

bool ui_icon_button(const char *id, UiIcon icon, float hit_size, bool active, ImU32 color, const char *tooltip)
{
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(hit_size, hit_size));
    const ui_kbd::ItemResult kb = ui_kbd::item(ui_m().radius_sm);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 max(pos.x + hit_size, pos.y + hit_size);
    if (active)
        dl->AddRectFilled(pos, max, ui_accent_u32(0.18f), ui_m().radius_sm);
    else if (hovered)
        dl->AddRectFilled(pos, max, ui_accent_u32(kb.focused ? 0.14f : 0.06f), ui_m().radius_sm);
    const ImU32 col = color ? color : (active ? ui_accent_text_u32() : (hovered ? ui_text_u32() : ui_text_dim_u32()));
    const float icon_s = hit_size * 0.52f;
    const float thick = clampf(icon_s * 0.096f, 1.3f, 2.0f);
    ui_draw_icon(dl, icon, ImVec2(pos.x + hit_size * 0.5f, pos.y + hit_size * 0.5f), icon_s, col, thick);
    if (tooltip && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}
