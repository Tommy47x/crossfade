#pragma once

#include "align_types.h"
#include "inspector_format.h"
#include "ui.h"

#include <string>
#include <vector>

namespace autosync
{

bool onnx_compiled();
void poll(AppState &state);
bool is_busy();
bool is_busy_for(const std::string &track_id);
bool can_auto_sync(const Track &track);
std::string disabled_reason();

bool start_for_track(AppState &state, const Track &track, bool force = false);
bool start_for_studio(AppState &state, bool force = false);
void cancel();
void revert(AppState &state);

bool has_result(const std::string &track_id);
bool is_applied(const std::string &track_id);
bool was_cached_hit(const std::string &track_id);
std::string error_for(const std::string &track_id);
std::string progress_stage(const std::string &track_id);
int progress_percent(const std::string &track_id);

// Background scheduler / governor status and settings controls.
std::string status_line(AppState &state);
void set_pause_one_hour(bool paused);
bool is_pause_one_hour_active();
double pause_remaining_seconds();
// Returns "On battery", "Fullscreen/game", ... or empty when calm, plus live
// stats for the Settings card.
std::string governor_reason(AppState &state);
// F4 Auto-Sync Inspector snapshot (only called while the overlay is open).
inspector::AutosyncSnapshot inspector_snapshot(AppState &state);
bool studio_result_matches(const std::string &track_id);
int result_line_count();
std::string result_line_text(int index);
void nudge_result_line(AppState &state, int line_index, int delta_ms);

// UI controls shared by the Lyrics panel and Studio.
void draw_controls(AppState &state, const Track &track, const char *context);
void draw_studio_line_editor(AppState &state);

} // namespace autosync
