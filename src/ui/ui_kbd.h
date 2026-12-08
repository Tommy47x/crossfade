#pragma once

#include "imgui.h"

#include <cstdint>
#include <memory>

struct AppState;

// ----------------------------------------------------------------------
// Vim-style keyboard navigation.
//
// The app draws most of its surfaces with ImGui's immediate-mode API and
// hit-tests them with InvisibleButton + IsItemClicked(). ImGui's own keyboard
// nav cannot drive them reliably because long lists are virtualized (rows
// outside the viewport are never submitted). This module owns a small focus
// model instead:
//
//   * every clickable widget registers itself for the frame (rect + ImGuiID),
//   * track lists and card grids register a count/pitch/columns instead of
//     every row, so the cursor works beyond the viewport,
//   * the main loop forwards key events here, and the draw code consumes the
//     resulting one-frame activation / action requests.
//
// Menus and native ImGui widgets keep using ImGui's own keyboard nav: while a
// popup is open this module translates j/k/h/l to arrow keys and otherwise
// steps aside.
// ----------------------------------------------------------------------
namespace ui_kbd
{

enum class Action
{
    None,
    Like,
    Queue,
    Playlist,
    Radio,
    Album,
    Artist,
    CopyLink,
    Download,
    Delete,
    Select,
    MoveUp,
    MoveDown
};

// ---- Frame lifecycle ------------------------------------------------
// frame_begin() runs after ImGui::NewFrame(), frame_end() before Render().
void frame_begin(AppState &state);
void frame_end(AppState &state);

bool enabled();
bool popup_open();
// A widget or list currently owns the keyboard cursor.
bool has_focus();
// Move the cursor to the page's natural first item after this frame. Used by
// the search fields when Enter commits a query.
void request_default_focus();

// Returns true when the key press was consumed by the navigation layer.
bool handle_key(AppState &state, int sdl_key, uint32_t mods, bool repeat);

// ---- Scopes ---------------------------------------------------------
// Coarse regions used by Tab: "sidebar", "header", "content", "lyrics",
// "bottom". Entries registered between begin/end belong to that region.
void scope_begin(const char *name);
void scope_end();

// ---- Single widgets -------------------------------------------------
struct ItemResult
{
    bool focused = false;
    bool activated = false;
    // True on the frame the cursor moved onto this item (it was scrolled
    // into view), used by the lyrics panel to sync its manual scroll target.
    bool scrolled = false;
    // -1 / +1 when h/l (or Left/Right) nudged an adjustable item (slider).
    int adjust = 0;
};

// Registers the item that was just submitted (GetItemID / GetItemRect).
// `rounding` < 0 follows the current ImGui frame rounding. Adjustable items
// consume h/l and Left/Right for value changes instead of moving focus.
ItemResult item(float rounding = -1.0f, bool adjustable = false);
// Same, for widgets whose item rect/ID differ from the last submitted item
// (combos: the popup items are submitted after BeginCombo).
ItemResult item_rect(ImGuiID id, ImVec2 min, ImVec2 max, float rounding = -1.0f,
                     bool adjustable = false);

// Registers a native ImGui text field and asks ImGui to focus it next frame
// when Enter is pressed on it.
ItemResult item_text(float rounding = -1.0f);
// Hand-off to a native ImGui text field: activation focuses it next frame.
bool native_focus_wanted(ImGuiID id);
// Open a BeginCombo() popup by its combo id.
void open_combo(const char *label);

// ---- Vimium-style hint mode -----------------------------------------
// `f` labels every visible clickable surface with a short key sequence.
// Typing the label activates that widget/row; Esc cancels.
void hint_row(int index, ImVec2 min, ImVec2 max);
bool hint_mode();
void cancel_hints();
void draw_overlay();

// `:` command palette (top-most overlay drawn after every other window).
void draw_palette(AppState &state);
void draw_ring(ImVec2 a, ImVec2 b, float rounding);

// Hides the small widgets a track row submits (the "More" button, inline
// delete pill) from keyboard navigation: the row itself is the focus target.
struct SuspendItems
{
    SuspendItems();
    ~SuspendItems();
    SuspendItems(const SuspendItems &) = delete;
    SuspendItems &operator=(const SuspendItems &) = delete;
};

// ---- Track lists and card grids ------------------------------------
// RAII scope: one active list at a time. Rows consult it through
// row_focused() / row_activated(). `count` is the number of items, `pitch`
// the row height (content units) and `columns` > 1 for card grids.
struct ListScope
{
    ListScope();
    ~ListScope();
    ListScope(const ListScope &) = delete;
    ListScope &operator=(const ListScope &) = delete;
    ListScope(ListScope &&) noexcept;
    ListScope &operator=(ListScope &&) noexcept;

    int cursor = 0;
    int count = 0;
    int columns = 1;
    bool focused = false;

    struct Impl;
    std::unique_ptr<Impl> impl;
};

ListScope list_begin(const char *id, int count, float pitch, int columns = 1);
void list_include(ImGuiListClipper &clipper);
int list_cursor();
bool list_focused();

// Row helpers used by ui_track_row() / ui_media_card().
bool row_focused(int index);
bool row_activated(int index);
bool row_menu_requested(int index);
Action row_action(int index);
// Mouse click on a row: move the keyboard cursor there so the ring and the
// click stay in sync.
void row_clicked(int index);
// True once after the cursor moved to this row: card grids use it to centre
// the focused card without fighting a manual wheel scroll.
bool row_scroll_requested(int index);
// Visual selection (`V`): the row is inside the anchor..cursor range.
bool row_in_visual_range(int index);
bool visual_mode();

} // namespace ui_kbd
