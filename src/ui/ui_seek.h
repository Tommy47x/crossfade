#pragma once

#include "imgui.h"
#include "mpvplayer.h"

#include <functional>
#include <string>

struct AppState;

// Shared geometry/hover/drawing helpers for every seek bar in the app:
// the top-edge wavy bar, the inline transport seek bar and the fullscreen
// playback dock. Keeping the maths and marker rules in one place makes all
// three bars agree on buffered ranges, chapters and hover previews.

struct SeekHoverInfo
{
    float frac = 0.0f;
    float x = 0.0f;
    double time = 0.0;
    std::string time_label;
    std::string chapter_title;
};

float ui_seek_frac_for_x(float x, float bar_x, float bar_w);
double ui_seek_time_for_x(float x, float bar_x, float bar_w, double duration);
float ui_seek_x_for_time(double time, double duration, float bar_x, float bar_w);
// M:SS under one hour; H:MM:SS at one hour or longer (based on `seconds`).
std::string ui_seek_format_time(double seconds, double duration);
// Index of the chapter covering `time`, or -1 before the first chapter.
int ui_seek_chapter_index(const PlaybackTimeline &timeline, double time);
std::string current_chapter_title(const PlaybackTimeline &timeline, double playback_time);
SeekHoverInfo ui_seek_hover_info(const PlaybackTimeline &timeline, float mouse_x,
                                 float bar_x, float bar_w, double duration,
                                 bool dragging = false, double drag_time = 0.0);
// Current track timeline: mpv's cached buffered/chapter state plus YouTube
// chapters fetched off-thread for the playing video.
PlaybackTimeline ui_playback_timeline(const AppState &state, const MpvPlayer &player);

// Buffered [start,end] segments behind the played fill. `rounding` matches the
// host track's corner rounding (0 for the square top-edge bar).
void ui_seek_draw_buffered_ranges(ImDrawList *dl, const PlaybackTimeline &timeline,
                                  float bar_x, float center_y, float bar_w,
                                  float track_h, float alpha, float rounding = 0.0f);
// Chapter markers. `wavy_bar` draws quiet curve-mounted dots (top-edge wave);
// flat bars stay clean at rest and show only subtle internal notches while
// hovered. `total_duration` must match the playhead/tooltip duration so
// chapter boundaries and hover lookup align exactly. Tightly packed markers
// are suppressed visually while hover lookup still sees every chapter.
void ui_seek_draw_chapter_markers(ImDrawList *dl, const PlaybackTimeline &timeline,
                                  float bar_x, float bar_w, double total_duration,
                                  float center_y, float track_h, float alpha,
                                  double current_time, double hover_time,
                                  bool show_hover, bool wavy_bar,
                                  const std::function<float(float)> &wave_y = {});
// Subtle preview dot at the hovered/dragged x position (no vertical line).
void ui_seek_draw_hover_indicator(ImDrawList *dl, float x, float center_y,
                                  float alpha);
// Compact dark preview tooltip above the cursor, clamped to the display. The
// optional extra label is used by the immersive dock's lyric preview.
void ui_seek_draw_tooltip(ImDrawList *dl, const PlaybackTimeline &timeline,
                          double hover_time, double duration, float hover_x,
                          float anchor_y, float alpha,
                          const std::string &extra_label = std::string());
