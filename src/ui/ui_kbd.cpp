#include "ui_kbd.h"

#include "app_state.h"
#include "shortcuts.h"
#include "ui.h"

#include <SDL.h>
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace ui_kbd
{
namespace
{

struct Entry
{
    ImGuiID id = 0;
    ImVec2 min{0.0f, 0.0f};
    ImVec2 max{0.0f, 0.0f};
    bool is_list = false;
    bool adjustable = false;
    int count = 0;
    int columns = 1;
    float pitch = 0.0f;
    std::string scope;
};

std::vector<Entry> g_entries;
std::string g_scope = "content";
std::vector<std::string> g_scope_stack;

ImGuiID g_focus_item = 0;
ImGuiID g_focus_list = 0;
std::string g_focus_scope;
std::unordered_map<ImGuiID, int> g_cursor;
std::unordered_map<std::string, ImGuiID> g_scope_last;

bool g_active = false;
bool g_activation = false;
int g_adjust = 0;
bool g_menu_request = false;
Action g_action = Action::None;
bool g_popup_open = false;

ImGuiID g_scroll_list = 0;
ImGuiID g_scroll_item = 0;
ImGuiID g_native_focus_id = 0;

struct HintTarget
{
    bool is_row = false;
    ImGuiID item = 0;
    ImGuiID list = 0;
    int index = 0;
    ImVec2 min{0.0f, 0.0f};
    ImVec2 max{0.0f, 0.0f};
};

bool g_hint_mode = false;
std::string g_hint_query;
std::vector<HintTarget> g_hint_targets;

bool g_visual = false;
ImGuiID g_visual_list = 0;
int g_visual_anchor = -1;

bool g_palette_open = false;
bool g_palette_focus = false;
char g_palette_buf[160] = "";

uint32_t g_last_g_ms = 0;
bool g_g_pending = false;

int g_last_tab = -1;
bool g_was_active = false;
bool g_focus_default_requested = false;
double g_focus_default_deadline = 0.0;
ImGuiKey g_deferred_popup_key = ImGuiKey_None;
std::vector<ImGuiKey> g_injected;

const char *const kScopes[] = {"sidebar", "header", "content", "lyrics", "bottom"};

constexpr uint32_t kAllMods =
    SHORTCUT_MOD_CTRL | SHORTCUT_MOD_SHIFT | SHORTCUT_MOD_ALT;

bool no_mods(uint32_t mods)
{
    return (mods & kAllMods) == 0;
}

bool ctrl_only(uint32_t mods)
{
    return (mods & SHORTCUT_MOD_CTRL) && !(mods & (SHORTCUT_MOD_SHIFT | SHORTCUT_MOD_ALT));
}

bool shift_only(uint32_t mods)
{
    return (mods & SHORTCUT_MOD_SHIFT) && !(mods & (SHORTCUT_MOD_CTRL | SHORTCUT_MOD_ALT));
}

const Entry *find_entry(ImGuiID id, bool list)
{
    for (const Entry &e : g_entries)
        if (e.id == id && e.is_list == list)
            return &e;
    return nullptr;
}

const Entry *focused_entry()
{
    if (g_focus_list)
        return find_entry(g_focus_list, true);
    if (g_focus_item)
        return find_entry(g_focus_item, false);
    return nullptr;
}

void remember_focus_scope()
{
    const Entry *e = focused_entry();
    if (!e)
    {
        g_focus_scope.clear();
        return;
    }
    g_focus_scope = e->scope;
    g_scope_last[e->scope] = e->id;
}

void set_focus(const Entry &e)
{
    if (e.is_list)
    {
        g_focus_list = e.id;
        g_focus_item = 0;
        g_scroll_list = e.id;
        g_scroll_item = 0;
    }
    else
    {
        g_focus_item = e.id;
        g_focus_list = 0;
        g_scroll_item = e.id;
    }
    g_focus_scope = e.scope;
    g_scope_last[e.scope] = e.id;
}

void clear_focus()
{
    g_focus_item = 0;
    g_focus_list = 0;
    g_focus_scope.clear();
}

bool entry_visible(const Entry &e)
{
    // Scrollable pages submit every widget (Settings has no clipper), so the
    // first entry in draw order can sit far above or below the viewport. Never
    // put the keyboard cursor on something the user cannot see.
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    return e.max.x > 1.0f && e.min.x < size.x - 1.0f && e.max.y > 1.0f &&
           e.min.y < size.y - 1.0f;
}

bool scope_has_entries(const std::string &scope)
{
    for (const Entry &e : g_entries)
        if (e.scope == scope && entry_visible(e))
            return true;
    return false;
}

void focus_first_in_scope(const std::string &scope)
{
    auto last = g_scope_last.find(scope);
    if (last != g_scope_last.end())
    {
        for (const Entry &e : g_entries)
            if (e.scope == scope && e.id == last->second && entry_visible(e))
            {
                set_focus(e);
                return;
            }
    }
    for (const Entry &e : g_entries)
        if (e.scope == scope && entry_visible(e))
        {
            set_focus(e);
            return;
        }
}

bool focus_first_content_list()
{
    for (const Entry &e : g_entries)
        if (e.scope == "content" && e.is_list && e.count > 0 && entry_visible(e))
        {
            set_focus(e);
            return true;
        }
    return false;
}

// First content list is the natural landing point after a tab switch.
void focus_default()
{
    for (const Entry &e : g_entries)
        if (e.scope == "content" && e.is_list && e.count > 0 && entry_visible(e))
        {
            set_focus(e);
            return;
        }
    for (const Entry &e : g_entries)
        if (e.scope == "content" && entry_visible(e))
        {
            set_focus(e);
            return;
        }
    for (const Entry &e : g_entries)
        if (entry_visible(e))
        {
            set_focus(e);
            return;
        }
    if (!g_entries.empty())
        set_focus(g_entries.front());
}

ImVec2 center_of(const Entry &e)
{
    return ImVec2((e.min.x + e.max.x) * 0.5f, (e.min.y + e.max.y) * 0.5f);
}

// Nearest entry in a screen direction (0 left, 1 right, 2 up, 3 down).
const Entry *nearest_in_direction(const Entry &from, int dir)
{
    const ImVec2 a = center_of(from);
    const Entry *best = nullptr;
    float best_score = 0.0f;
    for (const Entry &e : g_entries)
    {
        if (e.id == from.id && e.is_list == from.is_list)
            continue;
        if (e.max.x <= e.min.x || e.max.y <= e.min.y)
            continue;
        if (!entry_visible(e))
            continue;
        const ImVec2 b = center_of(e);
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        float primary = 0.0f;
        float secondary = 0.0f;
        if (dir == 0 || dir == 1)
        {
            if (dir == 0 ? dx > -4.0f : dx < 4.0f)
                continue;
            primary = dir == 0 ? -dx : dx;
            secondary = std::fabs(dy);
            // Keep sideways movement in the same visual band: without this a
            // bottom-bar icon far to the right would beat the lyrics panel.
            // A focused *item* (settings rail, toolbars) may still need to
            // jump to a column whose first control is offset vertically, so
            // fall back to the nearest column rather than doing nothing.
            const bool overlap_y = !(e.max.y < from.min.y || e.min.y > from.max.y);
            if (!overlap_y)
            {
                if (from.is_list)
                    continue;
                primary += 2.0e5f;
            }
            // Prefer the neighbouring column inside the same region (the
            // settings rail should reach its own content column before the
            // lyrics panel on the far right).
            if (!from.is_list && e.scope != from.scope)
                primary += 1.0e6f;
        }
        else
        {
            if (dir == 2)
            {
                if (dy > -4.0f)
                    continue;
                primary = -dy;
            }
            else
            {
                if (dy < 4.0f)
                    continue;
                primary = dy;
            }
            secondary = std::fabs(dx);
            // Prefer entries that sit in the same horizontal band. Without
            // this, moving down from the centred search field pick could
            // jump into the far-left sidebar because one item there happened
            // to be a few pixels closer vertically.
            const bool overlap_x = !(e.max.x < from.min.x || e.min.x > from.max.x);
            if (!overlap_x)
                primary += 1.0e6f;
        }
        const float score = primary * 1000.0f + secondary;
        if (!best || score < best_score)
        {
            best = &e;
            best_score = score;
        }
    }
    return best;
}

void move_cursor(int delta)
{
    auto it = g_cursor.find(g_focus_list);
    int cursor = it == g_cursor.end() ? 0 : it->second;
    const Entry *e = find_entry(g_focus_list, true);
    const int count = e ? e->count : 0;
    if (count <= 0)
        return;
    const int next = std::max(0, std::min(count - 1, cursor + delta));
    if (next == cursor)
    {
        // At an edge: leave the list in that direction so the user can reach
        // hero buttons, the lyrics panel or the bottom bar.
        if (e)
        {
            const Entry *target = nearest_in_direction(
                *e, delta > 0 ? 3 : 2);
            if (target)
            {
                set_focus(*target);
                return;
            }
        }
        return;
    }
    g_cursor[g_focus_list] = next;
    g_scroll_list = g_focus_list;
}

void move_linear_in_scope(int delta)
{
    const Entry *cur = focused_entry();
    if (!cur)
        return;
    // Collect entries of the same scope in registration (top-to-bottom) order.
    std::vector<const Entry *> peers;
    for (const Entry &e : g_entries)
        if (e.scope == cur->scope)
            peers.push_back(&e);
    if (peers.size() < 2)
        return;
    int index = 0;
    for (int i = 0; i < (int)peers.size(); ++i)
        if (peers[i]->id == cur->id && peers[i]->is_list == cur->is_list)
            index = i;
    index = std::max(0, std::min((int)peers.size() - 1, index + delta));
    set_focus(*peers[index]);
}

void move_direction(int dir, bool half_page)
{
    if (!focused_entry())
    {
        focus_default();
        if (!focused_entry())
            return;
    }
    if (g_focus_list)
    {
        const Entry *e = find_entry(g_focus_list, true);
        const int columns = e && e->columns > 0 ? e->columns : 1;
        if (dir == 2 || dir == 3)
        {
            int step = columns;
            if (half_page)
            {
                const float pitch = e && e->pitch > 0.0f ? e->pitch : 1.0f;
                const float view_h = e ? std::max(1.0f, e->max.y - e->min.y) : 1.0f;
                const int rows = std::max(1, (int)(view_h / pitch));
                step = std::max(1, rows / 2) * columns;
            }
            move_cursor(dir == 3 ? step : -step);
            return;
        }
        if (columns > 1)
        {
            if (half_page)
            {
                move_cursor(dir == 1 ? columns : -columns);
                return;
            }
            const int col = e && e->count > 0 ? (g_cursor[g_focus_list] % columns) : 0;
            if (dir == 1 && col + 1 < columns)
            {
                move_cursor(1);
                return;
            }
            if (dir == 0 && col > 0)
            {
                move_cursor(-1);
                return;
            }
        }
        // Single-column list (or the edge of a grid): leave in that
        // direction.
        if (e)
        {
            const Entry *target = nearest_in_direction(*e, dir);
            if (target)
            {
                set_focus(*target);
                return;
            }
        }
        return;
    }
    const Entry *cur = focused_entry();
    if (!cur)
        return;
    if (half_page)
        move_linear_in_scope(dir == 3 ? 6 : -6);
    else
    {
        const Entry *target = nearest_in_direction(*cur, dir);
        if (target)
            set_focus(*target);
    }
}

bool cycle_scope(int dir)
{
    const int n = (int)(sizeof(kScopes) / sizeof(kScopes[0]));
    int start = -1;
    for (int i = 0; i < n; ++i)
        if (g_focus_scope == kScopes[i])
        {
            start = i;
            break;
        }
    if (start < 0)
        start = dir > 0 ? n - 1 : 0;
    for (int step = 1; step <= n; ++step)
    {
        const int i = (start + dir * step + n * 2) % n;
        if (scope_has_entries(kScopes[i]))
        {
            focus_first_in_scope(kScopes[i]);
            return true;
        }
    }
    return false;
}

void cursor_to_edge(bool to_end)
{
    if (!focused_entry())
        focus_default();
    if (g_focus_list)
    {
        const Entry *e = find_entry(g_focus_list, true);
        if (!e || e->count <= 0)
            return;
        g_cursor[g_focus_list] = to_end ? e->count - 1 : 0;
        g_scroll_list = g_focus_list;
        return;
    }
    const Entry *cur = focused_entry();
    if (!cur)
        return;
    const Entry *pick = nullptr;
    for (const Entry &e : g_entries)
    {
        if (e.scope != cur->scope)
            continue;
        if (!pick)
        {
            pick = &e;
            continue;
        }
        if (to_end ? e.min.y >= pick->min.y : e.min.y <= pick->min.y)
            pick = &e;
    }
    if (pick)
        set_focus(*pick);
}

Action action_for_key(int key, uint32_t mods)
{
    if (shortcut_matches("row_like", key, mods))
        return Action::Like;
    if (shortcut_matches("row_queue", key, mods))
        return Action::Queue;
    if (shortcut_matches("row_playlist", key, mods))
        return Action::Playlist;
    if (shortcut_matches("row_radio", key, mods))
        return Action::Radio;
    if (shortcut_matches("row_album", key, mods))
        return Action::Album;
    if (shortcut_matches("row_artist", key, mods))
        return Action::Artist;
    if (shortcut_matches("row_copy", key, mods))
        return Action::CopyLink;
    if (shortcut_matches("row_download", key, mods))
        return Action::Download;
    if (shortcut_matches("row_delete", key, mods))
        return Action::Delete;
    if (shortcut_matches("row_select", key, mods))
        return Action::Select;
    if (shortcut_matches("row_move_down", key, mods))
        return Action::MoveDown;
    if (shortcut_matches("row_move_up", key, mods))
        return Action::MoveUp;
    return Action::None;
}

} // namespace

// ----------------------------------------------------------------------
// List scope
// ----------------------------------------------------------------------
struct ListScope::Impl
{
    ImGuiID id = 0;
    int count = 0;
    int cursor = 0;
    int columns = 1;
    float pitch = 1.0f;
    bool focused = false;
    bool scroll_pending = false;
    Impl *prev = nullptr;
};

namespace
{
ListScope::Impl *g_list = nullptr;
}

ListScope::ListScope() = default;
ListScope::~ListScope()
{
    if (impl)
    {
        if (g_list == impl.get())
            g_list = impl->prev;
    }
}

ListScope::ListScope(ListScope &&other) noexcept
    : cursor(other.cursor), count(other.count), columns(other.columns),
      focused(other.focused), impl(std::move(other.impl))
{
    other.cursor = 0;
    other.count = 0;
    other.focused = false;
}

ListScope &ListScope::operator=(ListScope &&other) noexcept
{
    if (this != &other)
    {
        if (impl && g_list == impl.get())
            g_list = impl->prev;
        cursor = other.cursor;
        count = other.count;
        columns = other.columns;
        focused = other.focused;
        impl = std::move(other.impl);
        other.cursor = 0;
        other.count = 0;
        other.focused = false;
        if (impl)
            g_list = impl.get();
    }
    return *this;
}

ListScope list_begin(const char *id, int count, float pitch, int columns)
{
    ListScope scope;
    scope.impl = std::make_unique<ListScope::Impl>();
    ListScope::Impl *impl = scope.impl.get();
    impl->prev = g_list;
    g_list = impl;

    impl->id = ImGui::GetID(id ? id : "##kbd_list");
    impl->count = std::max(0, count);
    impl->columns = std::max(1, columns);
    impl->pitch = pitch > 0.0f ? pitch : 1.0f;
    impl->focused = enabled() && g_focus_list == impl->id && impl->count > 0;

    auto it = g_cursor.find(impl->id);
    int cursor = it == g_cursor.end() ? 0 : it->second;
    if (impl->count > 0)
        cursor = std::max(0, std::min(impl->count - 1, cursor));
    else
        cursor = 0;
    g_cursor[impl->id] = cursor;
    impl->cursor = cursor;

    Entry e;
    e.id = impl->id;
    e.min = ImGui::GetWindowPos();
    e.max = ImVec2(e.min.x + ImGui::GetWindowSize().x, e.min.y + ImGui::GetWindowSize().y);
    e.is_list = true;
    e.count = impl->count;
    e.columns = impl->columns;
    e.pitch = impl->pitch;
    e.scope = g_scope;
    g_entries.push_back(e);

    if (impl->focused && g_scroll_list == impl->id && impl->count > 0)
    {
        g_scroll_list = 0;
        impl->scroll_pending = true;
        const float start = ImGui::GetCursorPosY();
        const float row_top = start + (float)(cursor / impl->columns) * impl->pitch;
        const float row_bottom = row_top + impl->pitch;
        const float pad = ImGui::GetStyle().WindowPadding.y + 10.0f;
        const float view_top = ImGui::GetScrollY();
        const float view_h = ImGui::GetWindowHeight();
        if (row_top < view_top + pad)
        {
            ImGui::SetScrollY(std::max(0.0f, row_top - pad));
            // Drop the wheel's virtual target so the next wheel event starts
            // from where the keyboard put us instead of gliding back.
            reset_wheel_scroll();
        }
        else if (row_bottom > view_top + view_h - pad)
        {
            ImGui::SetScrollY(std::max(0.0f, row_bottom - view_h + pad));
            reset_wheel_scroll();
        }
    }

    scope.cursor = impl->cursor;
    scope.count = impl->count;
    scope.columns = impl->columns;
    scope.focused = impl->focused;
    return scope;
}

void list_include(ImGuiListClipper &clipper)
{
    if (g_list && g_list->focused && g_list->count > 0)
        clipper.IncludeItemByIndex(g_list->cursor);
}

int list_cursor()
{
    return g_list ? g_list->cursor : 0;
}

bool list_focused()
{
    return g_list && g_list->focused;
}

bool row_focused(int index)
{
    return g_list && g_list->focused && g_list->cursor == index;
}

bool row_activated(int index)
{
    if (!g_list || !g_list->focused || g_list->cursor != index)
        return false;
    if (!g_activation)
        return false;
    g_activation = false;
    return true;
}

bool row_menu_requested(int index)
{
    if (!g_list || !g_list->focused || g_list->cursor != index)
        return false;
    if (!g_menu_request)
        return false;
    g_menu_request = false;
    return true;
}

Action row_action(int index)
{
    if (!g_list || !g_list->focused || g_list->cursor != index)
        return Action::None;
    const Action a = g_action;
    g_action = Action::None;
    return a;
}

bool row_scroll_requested(int index)
{
    if (!g_list || !g_list->focused || g_list->cursor != index)
        return false;
    if (!g_list->scroll_pending)
        return false;
    g_list->scroll_pending = false;
    return true;
}

void hint_row(int index, ImVec2 min, ImVec2 max)
{
    if (!g_active || !g_list || index < 0 || index >= g_list->count)
        return;
    HintTarget t;
    t.is_row = true;
    t.list = g_list->id;
    t.index = index;
    t.min = min;
    t.max = max;
    g_hint_targets.push_back(t);
}

namespace
{
const char *const kHintLetters = "asdfghjklqwertyuiopzxcvbnm";

std::vector<const HintTarget *> sorted_hint_targets()
{
    std::vector<const HintTarget *> list;
    list.reserve(g_hint_targets.size());
    for (const HintTarget &t : g_hint_targets)
    {
        if (t.max.x <= t.min.x || t.max.y <= t.min.y)
            continue;
        if (t.max.x < 0.0f || t.min.y > ImGui::GetIO().DisplaySize.y)
            continue;
        list.push_back(&t);
    }
    std::sort(list.begin(), list.end(), [](const HintTarget *a, const HintTarget *b) {
        if (a->min.y != b->min.y)
            return a->min.y < b->min.y;
        return a->min.x < b->min.x;
    });
    return list;
}

std::string hint_label(size_t index, size_t total)
{
    if (total <= 26)
        return std::string(1, kHintLetters[index]);
    const size_t n = 26;
    return std::string(1, kHintLetters[index / n]) +
           std::string(1, kHintLetters[index % n]);
}

void activate_hint(const HintTarget &t)
{
    if (t.is_row)
    {
        const Entry *list = find_entry(t.list, true);
        if (!list)
            return;
        g_cursor[t.list] = t.index;
        g_focus_list = t.list;
        g_focus_item = 0;
        g_focus_scope = list->scope;
        g_scope_last[list->scope] = list->id;
        g_activation = true;
    }
    else
    {
        const Entry *item = find_entry(t.item, false);
        g_focus_item = t.item;
        g_focus_list = 0;
        if (item)
        {
            g_focus_scope = item->scope;
            g_scope_last[item->scope] = item->id;
        }
        g_activation = true;
    }
    cancel_hints();
}

bool handle_hint_key(int key, uint32_t mods, bool repeat)
{
    if (repeat)
        return true;
    if (key == SDLK_ESCAPE)
    {
        cancel_hints();
        return true;
    }
    if (key == SDLK_BACKSPACE)
    {
        if (!g_hint_query.empty())
            g_hint_query.pop_back();
        return true;
    }
    if (mods != 0 || key < SDLK_a || key > SDLK_z)
    {
        cancel_hints();
        return true;
    }
    g_hint_query.push_back((char)key);

    const std::vector<const HintTarget *> targets = sorted_hint_targets();
    size_t match_index = 0;
    int matches = 0;
    for (size_t i = 0; i < targets.size(); ++i)
    {
        const std::string label = hint_label(i, targets.size());
        if (label.compare(0, g_hint_query.size(), g_hint_query) == 0)
        {
            ++matches;
            match_index = i;
        }
    }
    if (matches == 0)
    {
        cancel_hints();
        return true;
    }
    if (matches == 1)
    {
        const std::string label = hint_label(match_index, targets.size());
        if (label.size() == g_hint_query.size())
            activate_hint(*targets[match_index]);
    }
    return true;
}
} // namespace

bool hint_mode()
{
    return g_hint_mode;
}

bool visual_mode()
{
    return g_visual;
}

bool row_in_visual_range(int index)
{
    if (!g_active || !g_visual || !g_list || g_list->id != g_visual_list)
        return false;
    if (g_visual_anchor < 0)
        return false;
    const int lo = std::min(g_visual_anchor, g_list->cursor);
    const int hi = std::max(g_visual_anchor, g_list->cursor);
    return index >= lo && index <= hi;
}

void cancel_hints()
{
    g_hint_mode = false;
    g_hint_query.clear();
}

void row_clicked(int index)
{
    if (!g_active || !g_list || index < 0 || index >= g_list->count)
        return;
    const Entry *list = find_entry(g_list->id, true);
    if (!list)
        return;
    g_cursor[g_list->id] = index;
    g_list->cursor = index;
    g_focus_list = g_list->id;
    g_focus_item = 0;
    g_focus_scope = list->scope;
    g_scope_last[list->scope] = list->id;
}

// ----------------------------------------------------------------------
// Frame lifecycle
// ----------------------------------------------------------------------
void frame_begin(AppState &state)
{
    ImGuiIO &io = ImGui::GetIO();
    for (ImGuiKey key : g_injected)
        io.AddKeyEvent(key, false);
    g_injected.clear();

    // A menu opened by `m` and a quick `j` can arrive in the same SDL event
    // batch (before the popup exists). Replay the movement key now; ImGui sees
    // it as a normal press in the upcoming frame.
    if (g_deferred_popup_key != ImGuiKey_None && g_popup_open)
    {
        io.AddKeyEvent(g_deferred_popup_key, true);
        g_injected.push_back(g_deferred_popup_key);
        g_deferred_popup_key = ImGuiKey_None;
    }

    g_entries.clear();
    g_hint_targets.clear();
    g_scope_stack.clear();
    g_scope = "content";

    g_active = state.settings.vim_navigation && state.current_tab != Tab::Studio;
    if (!g_active)
    {
        clear_focus();
        cancel_hints();
        g_visual = false;
        g_visual_list = 0;
        g_visual_anchor = -1;
        g_activation = false;
        g_adjust = 0;
        g_menu_request = false;
        g_action = Action::None;
        g_focus_default_requested = false;
    }
    g_list = nullptr;
}

void frame_end(AppState &state)
{
    g_popup_open = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!g_popup_open)
        g_deferred_popup_key = ImGuiKey_None;

    // Pick up a tab switch (or the Settings toggle) immediately so a Studio
    // key arriving right after the switch is not swallowed.
    g_active = state.settings.vim_navigation && state.current_tab != Tab::Studio;
    if (!g_active)
    {
        clear_focus();
        cancel_hints();
        g_visual = false;
        g_visual_list = 0;
        g_visual_anchor = -1;
        g_activation = false;
        g_adjust = 0;
        g_menu_request = false;
        g_action = Action::None;
        g_entries.clear();
        g_was_active = false;
        return;
    }

    // One-frame requests that nobody consumed must not leak into a later row.
    g_activation = false;
    g_adjust = 0;
    g_menu_request = false;
    g_action = Action::None;

    const bool tab_changed = g_last_tab >= 0 && g_last_tab != (int)state.current_tab;
    g_last_tab = (int)state.current_tab;

    if (!g_was_active)
    {
        // Turning the mode on: put the cursor somewhere visible.
        if (g_entries.size())
            focus_default();
        g_was_active = true;
    }
    else if (tab_changed)
    {
        if (g_focus_scope.empty() || g_focus_scope == "content")
            focus_default();
    }

    if (g_focus_default_requested)
    {
        // Wait a moment for an async search to publish its list; until then
        // the cursor stays in the search field instead of landing on a hero
        // button above the results.
        if (focus_first_content_list())
        {
            g_focus_default_requested = false;
        }
        else
        {
            // Leave the old region immediately (a sidebar item would
            // otherwise keep the cursor when the user presses j), but keep
            // waiting for an async list to appear.
            if (g_focus_scope != "content")
                focus_default();
            if (ImGui::GetTime() >= g_focus_default_deadline)
                g_focus_default_requested = false;
        }
    }

    if (!focused_entry())
    {
        if (g_focus_item || g_focus_list)
            clear_focus();
        if (!g_entries.empty())
            focus_default();
    }
    else
    {
        const Entry *e = focused_entry();
        if (e)
            g_scope_last[e->scope] = e->id;
    }
    remember_focus_scope();
    if (g_visual && (!g_focus_list || g_focus_list != g_visual_list))
    {
        g_visual = false;
        g_visual_list = 0;
        g_visual_anchor = -1;
    }
}

bool enabled()
{
    return g_active;
}

bool popup_open()
{
    return g_popup_open;
}

bool has_focus()
{
    return g_active && (g_focus_item != 0 || g_focus_list != 0);
}

void request_default_focus()
{
    if (g_active)
    {
        g_focus_default_requested = true;
        g_focus_default_deadline = ImGui::GetTime() + 1.5;
    }
}

// ----------------------------------------------------------------------
// Scopes
// ----------------------------------------------------------------------
void scope_begin(const char *name)
{
    g_scope_stack.push_back(g_scope);
    g_scope = name ? name : "content";
}

void scope_end()
{
    if (!g_scope_stack.empty())
    {
        g_scope = g_scope_stack.back();
        g_scope_stack.pop_back();
    }
}

// ----------------------------------------------------------------------
// Single items
// ----------------------------------------------------------------------
void draw_overlay()
{
    if (!g_hint_mode || !g_active)
        return;
    const std::vector<const HintTarget *> targets = sorted_hint_targets();
    if (targets.empty())
        return;

    const UiMetrics &m = ui_m();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *font = g_ui_fonts.medium;
    const float fs = 13.0f * m.text_scale;
    const ImU32 label_bg = ImGui::GetColorU32(ImGuiCol_NavCursor, 0.95f);
    const ImU32 label_fg = IM_COL32(18, 18, 22, 255);

    for (size_t i = 0; i < targets.size(); ++i)
    {
        const std::string label = hint_label(i, targets.size());
        if (!g_hint_query.empty() &&
            label.compare(0, g_hint_query.size(), g_hint_query) != 0)
            continue;
        const HintTarget &t = *targets[i];
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label.c_str());
        const float pad_x = 4.0f * m.layout_scale;
        const float pad_y = 2.0f * m.layout_scale;
        const ImVec2 a(t.min.x + 3.0f * m.layout_scale,
                       t.min.y + 3.0f * m.layout_scale);
        const ImVec2 b(a.x + ts.x + pad_x * 2.0f, a.y + ts.y + pad_y * 2.0f);
        dl->AddRectFilled(a, b, label_bg, 3.0f);
        dl->AddText(font, fs, ImVec2(a.x + pad_x, a.y + pad_y), label_fg,
                    label.c_str());
    }

    char status[96];
    if (g_hint_query.empty())
        std::snprintf(status, sizeof(status), "HINT  ·  type a label  ·  Esc cancels");
    else
        std::snprintf(status, sizeof(status), "HINT  ·  %s  ·  Esc cancels",
                      g_hint_query.c_str());
    ImFont *sf = g_ui_fonts.semibold;
    const float sfs = 15.0f * m.text_scale;
    const ImVec2 ts = sf->CalcTextSizeA(sfs, FLT_MAX, 0.0f, status);
    const ImVec2 io = ImGui::GetIO().DisplaySize;
    const float pad_x = 16.0f * m.layout_scale;
    const float pad_y = 8.0f * m.layout_scale;
    const ImVec2 a((io.x - ts.x - pad_x * 2.0f) * 0.5f, 12.0f * m.layout_scale);
    const ImVec2 b(a.x + ts.x + pad_x * 2.0f, a.y + ts.y + pad_y * 2.0f);
    dl->AddRectFilled(ImVec2(a.x - 2, a.y + 2), ImVec2(b.x + 2, b.y + 4),
                      IM_COL32(0, 0, 0, 80), 10.0f);
    dl->AddRectFilled(a, b, IM_COL32(20, 20, 24, 235), 10.0f);
    dl->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_NavCursor, 0.75f), 10.0f, 0, 1.0f);
    dl->AddText(sf, sfs, ImVec2(a.x + pad_x, a.y + pad_y), ui_text_u32(), status);
}

namespace
{
struct PaletteCommand
{
    const char *head;
    const char *label;
};

const PaletteCommand kPaletteCommands[] = {
    {"home", "Go to Home"},
    {"downloads", "Go to Downloads"},
    {"radio", "Go to Radio"},
    {"podcasts", "Go to Podcasts"},
    {"liked", "Go to Liked Songs"},
    {"history", "Go to History"},
    {"stats", "Go to Stats"},
    {"party", "Go to Party"},
    {"studio", "Go to Studio"},
    {"albums", "Go to Saved Albums"},
    {"artists", "Go to Saved Artists"},
    {"playlists", "Go to Playlists"},
    {"youtube", "Go to YouTube library"},
    {"queue", "Open Up Next queue"},
    {"settings", "Open Settings"},
    {"search", "Search  (search <query>)"},
    {"play", "Play"},
    {"pause", "Pause"},
    {"next", "Next track"},
    {"prev", "Previous track"},
    {"like", "Like / unlike the current track"},
    {"lyrics", "Toggle the lyrics panel"},
    {"immersive", "Full-screen lyrics"},
    {"theme", "Toggle day / night mode"},
    {"refresh", "Refresh the current feed"},
    {"vim", "Toggle Vim navigation"},
};

std::string lower_copy(std::string s)
{
    for (char &c : s)
        c = (char)std::tolower((unsigned char)c);
    return s;
}

void palette_execute(AppState &state, const char *raw)
{
    std::string text(raw ? raw : "");
    while (!text.empty() && text.front() == ' ')
        text.erase(text.begin());
    std::string head = text.substr(0, text.find(' '));
    std::string arg;
    const size_t sp = text.find(' ');
    if (sp != std::string::npos)
        arg = text.substr(sp + 1);
    while (!arg.empty() && arg.front() == ' ')
        arg.erase(arg.begin());
    head = lower_copy(head);

    auto go = [&](Tab tab) { ui_activate_tab(state, tab); };
    if (head == "home")
        go(Tab::Home);
    else if (head == "downloads")
        go(Tab::Downloads);
    else if (head == "radio")
        go(Tab::Radio);
    else if (head == "podcasts")
        go(Tab::Podcasts);
    else if (head == "liked")
        go(Tab::Liked);
    else if (head == "history")
        go(Tab::History);
    else if (head == "stats")
        go(Tab::Stats);
    else if (head == "party")
        go(Tab::Party);
    else if (head == "studio")
        go(Tab::Studio);
    else if (head == "albums")
        go(Tab::Albums);
    else if (head == "artists")
        go(Tab::Artists);
    else if (head == "playlists")
        go(Tab::Playlists);
    else if (head == "youtube")
        go(Tab::Playlists);
    else if (head == "queue")
        go(Tab::Queue);
    else if (head == "settings")
        go(Tab::Settings);
    else if (head == "search")
    {
        if (arg.empty())
            state.focus_search_requested = true;
        else
        {
            if (state.current_tab != Tab::Home)
                go(Tab::Home);
            ui_set_search(state, arg);
        }
    }
    else if (head == "play")
        state.user_play_requested = true;
    else if (head == "pause")
        state.user_pause_requested = true;
    else if (head == "next")
        state.next_requested = true;
    else if (head == "prev" || head == "previous")
        state.prev_requested = true;
    else if (head == "like")
    {
        Track t;
        t.id = state.current_track_id;
        t.title = state.current_title;
        t.artist = state.current_artist;
        t.thumbnail_url = state.current_thumbnail_url;
        t.album_id = state.current_album_id;
        t.artist_id = state.current_artist_id;
        if (!t.id.empty())
            toggle_like(state, t);
    }
    else if (head == "lyrics")
    {
        state.settings.lyrics_panel_open = !state.settings.lyrics_panel_open;
        save_settings(state.settings);
        if (state.settings.lyrics_panel_open)
        {
            state.lyrics_requested_id = state.current_track_id;
            state.lyrics_refresh_requested = true;
        }
    }
    else if (head == "immersive")
        ui_toggle_immersive_lyrics(state);
    else if (head == "theme")
    {
        state.settings.day_mode = !state.settings.day_mode;
        save_settings(state.settings);
    }
    else if (head == "refresh")
        state.refresh_requested = true;
    else if (head == "vim")
    {
        state.settings.vim_navigation = !state.settings.vim_navigation;
        save_settings(state.settings);
    }
    state.repaint_requested = true;
}

bool palette_matches(const std::string &query, const PaletteCommand &cmd)
{
    if (query.empty())
        return true;
    const std::string head = lower_copy(cmd.head);
    const std::string label = lower_copy(cmd.label);
    const std::string first = lower_copy(query.substr(0, query.find(' ')));
    return head.compare(0, first.size(), first) == 0 ||
           label.find(first) != std::string::npos;
}
} // namespace

void draw_palette(AppState &state)
{
    if (!g_palette_open)
        return;

    const UiMetrics &m = ui_m();
    ImGuiIO &io = ImGui::GetIO();
    const float width = std::min(620.0f * m.layout_scale,
                                 std::max(320.0f, io.DisplaySize.x - 60.0f));
    ImGui::SetNextWindowPos(
        ImVec2((io.DisplaySize.x - width) * 0.5f, io.DisplaySize.y * 0.16f),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, 520.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.space_4, m.space_3));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.06f, 0.06f, 0.07f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(m.space_3, m.space_2));
    ImGui::Begin("##kbd_palette", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse);

    if (g_palette_focus || ImGui::IsWindowAppearing())
    {
        ImGui::SetKeyboardFocusHere();
        g_palette_focus = false;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool submitted =
        ImGui::InputTextWithHint("##cmd", "Type a command…  (home, search, play, like, …)",
                                 g_palette_buf, sizeof(g_palette_buf),
                                 ImGuiInputTextFlags_EnterReturnsTrue);

    std::string query = lower_copy(std::string(g_palette_buf));
    ImGui::Dummy(ImVec2(0.0f, m.space_1));

    const PaletteCommand *first_match = nullptr;
    int shown = 0;
    for (const PaletteCommand &cmd : kPaletteCommands)
    {
        if (!palette_matches(query, cmd))
            continue;
        if (!first_match)
            first_match = &cmd;
        if (shown >= 8)
            continue;
        ImGui::PushID(cmd.head);
        const bool selected = shown == 0;
        if (ImGui::Selectable(cmd.label, selected, 0, ImVec2(0.0f, 30.0f * m.layout_scale)))
        {
            palette_execute(state, cmd.head);
            g_palette_open = false;
        }
        ImGui::PopID();
        ++shown;
    }
    if (!first_match)
        ImGui::TextDisabled("No matching command");

    if (submitted && first_match)
    {
        std::string full = std::string(first_match->head);
        const size_t sp = query.find(' ');
        if (sp != std::string::npos)
            full += " " + std::string(g_palette_buf + sp + 1);
        palette_execute(state, full.c_str());
        g_palette_open = false;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        g_palette_open = false;
    if (ImGui::IsMouseClicked(0) && !ImGui::IsWindowHovered())
        g_palette_open = false;

    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(2);
}

void draw_ring(ImVec2 a, ImVec2 b, float rounding)
{
    if (rounding < 0.0f)
        rounding = ImGui::GetStyle().FrameRounding;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImU32 soft = ImGui::GetColorU32(ImGuiCol_NavCursor, 0.22f);
    const ImU32 line = ImGui::GetColorU32(ImGuiCol_NavCursor, 0.90f);
    const ImVec2 grow(2.0f, 2.0f);
    dl->AddRect(ImVec2(a.x - grow.x, a.y - grow.y),
                ImVec2(b.x + grow.x, b.y + grow.y), soft, rounding + 2.0f, 0, 3.0f);
    dl->AddRect(a, b, line, rounding, 0, 1.6f);
}

namespace
{
int g_item_suspend = 0;
}

SuspendItems::SuspendItems()
{
    ++g_item_suspend;
}

SuspendItems::~SuspendItems()
{
    --g_item_suspend;
}

ItemResult item_rect(ImGuiID id, ImVec2 min, ImVec2 max, float rounding, bool adjustable)
{
    ItemResult r;
    if (!g_active || g_item_suspend > 0)
        return r;
    // Popups are driven by ImGui's own keyboard nav (see the hand-off in
    // handle_key); keeping them out of the custom geometry avoids two focus
    // rings fighting over the same dialog.
    if (ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_Popup)
        return r;
    if (id == 0)
        return r;
    Entry e;
    e.id = id;
    e.min = min;
    e.max = max;
    e.adjustable = adjustable;
    e.scope = g_scope;
    g_entries.push_back(e);

    HintTarget ht;
    ht.item = id;
    ht.min = min;
    ht.max = max;
    g_hint_targets.push_back(ht);

    r.focused = g_focus_item == id;
    if (r.focused)
    {
        g_scope_last[g_scope] = id;
        g_focus_scope = g_scope;
        if (g_activation)
        {
            g_activation = false;
            r.activated = true;
        }
        if (g_adjust != 0 && adjustable)
        {
            r.adjust = g_adjust;
            g_adjust = 0;
        }
        if (g_scroll_item == id)
        {
            g_scroll_item = 0;
            r.scrolled = true;
            ImGui::SetScrollHereY(0.5f);
        }
        draw_ring(min, max, rounding);
    }
    return r;
}

ItemResult item(float rounding, bool adjustable)
{
    return item_rect(ImGui::GetItemID(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                     rounding, adjustable);
}

ItemResult item_text(float rounding)
{
    const ImGuiID id = ImGui::GetItemID();
    ItemResult r = item_rect(id, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                             rounding, false);
    if (r.activated)
        g_native_focus_id = id;
    return r;
}

bool native_focus_wanted(ImGuiID id)
{
    if (!g_active || g_native_focus_id != id)
        return false;
    g_native_focus_id = 0;
    return true;
}

void open_combo(const char *label)
{
    if (!label)
        return;
    // BeginCombo() derives its popup id as ImHashStr("##ComboPopup", 0, id).
    ImGui::OpenPopup(ImHashStr("##ComboPopup", 0, ImGui::GetID(label)));
}

// ----------------------------------------------------------------------
// Key routing
// ----------------------------------------------------------------------
bool handle_key(AppState &state, int key, uint32_t mods, bool repeat)
{
    if (!g_active)
        return false;
    if (!state.rebind_shortcut_id.empty())
        return false;
    if (ImGui::GetIO().WantTextInput)
        return false;

    const Uint32 now_ms = SDL_GetTicks();

    // Hint mode captures every printable key until it resolves or is cancelled.
    if (g_hint_mode)
        return handle_hint_key(key, mods, repeat);

    // Any explicit navigation supersedes a pending "jump to the results".
    g_focus_default_requested = false;

    // ---- Popup hand-off: ImGui's own nav owns menus and combos. ----
    if (g_popup_open)
    {
        ImGuiKey arrow = ImGuiKey_None;
        if (key == SDLK_j || key == SDLK_DOWN)
            arrow = ImGuiKey_DownArrow;
        else if (key == SDLK_k || key == SDLK_UP)
            arrow = ImGuiKey_UpArrow;
        else if (key == SDLK_h || key == SDLK_LEFT)
            arrow = ImGuiKey_LeftArrow;
        else if (key == SDLK_l || key == SDLK_RIGHT)
            arrow = ImGuiKey_RightArrow;
        if (arrow != ImGuiKey_None)
        {
            // Feed ImGui a normal key press. frame_begin() releases it next
            // frame, so ImGui sees a real press transition. Consuming the raw
            // key also keeps it away from the volume/seek shortcuts.
            ImGui::GetIO().AddKeyEvent(arrow, true);
            g_injected.push_back(arrow);
            return true;
        }
        return false;
    }

    // A menu was requested in this same event batch (m + j before the frame
    // that opens the popup); replay the movement once it exists.
    if (g_menu_request)
    {
        if (key == SDLK_j || key == SDLK_DOWN)
        {
            g_deferred_popup_key = ImGuiKey_DownArrow;
            return true;
        }
        if (key == SDLK_k || key == SDLK_UP)
        {
            g_deferred_popup_key = ImGuiKey_UpArrow;
            return true;
        }
        if (key == SDLK_h || key == SDLK_LEFT)
        {
            g_deferred_popup_key = ImGuiKey_LeftArrow;
            return true;
        }
        if (key == SDLK_l || key == SDLK_RIGHT)
        {
            g_deferred_popup_key = ImGuiKey_RightArrow;
            return true;
        }
    }

    // ---- Vimium-style hints ----
    if (no_mods(mods) && key == SDLK_f && !state.video_active && !repeat)
    {
        cancel_hints();
        g_hint_mode = true;
        g_hint_query.clear();
        return true;
    }

    // ---- `:` command palette ----
    if (shift_only(mods) && key == SDLK_SEMICOLON && !repeat)
    {
        g_palette_open = true;
        g_palette_focus = true;
        g_palette_buf[0] = '\0';
        return true;
    }

    if (g_visual && key == SDLK_ESCAPE)
    {
        g_visual = false;
        g_visual_list = 0;
        g_visual_anchor = -1;
        return true;
    }

    if (g_visual && key == SDLK_v && no_mods(mods))
    {
        g_visual = false;
        g_visual_list = 0;
        g_visual_anchor = -1;
        return true;
    }

    if (shift_only(mods) && key == SDLK_v && !repeat)
    {
        if (!g_focus_list)
            return false;
        g_visual = !g_visual;
        if (g_visual)
        {
            g_visual_list = g_focus_list;
            const Entry *list = find_entry(g_focus_list, true);
            g_visual_anchor = list ? g_cursor[g_focus_list] : 0;
        }
        else
        {
            g_visual_list = 0;
            g_visual_anchor = -1;
        }
        return true;
    }

    if (key == SDLK_ESCAPE)
    {
        g_g_pending = false;
        return false; // existing back handling
    }

    // ---- Direct tab jumps ----
    if (ctrl_only(mods))
    {
        static const Tab tabs[] = {Tab::Home,     Tab::Downloads, Tab::Radio,
                                   Tab::Podcasts, Tab::Liked,     Tab::History,
                                   Tab::Stats,    Tab::Settings};
        int index = -1;
        if (key >= SDLK_1 && key <= SDLK_9)
            index = key - SDLK_1;
        else if (key == SDLK_0)
            index = 9;
        if (index >= 0 && index < (int)(sizeof(tabs) / sizeof(tabs[0])))
        {
            ui_activate_tab(state, tabs[index]);
            state.repaint_requested = true;
            return true;
        }
    }

    // ---- g prefix ----
    if (g_g_pending && now_ms - g_last_g_ms > 900)
        g_g_pending = false;

    if (no_mods(mods) && key == SDLK_g)
    {
        if (g_g_pending)
        {
            g_g_pending = false;
            cursor_to_edge(false);
        }
        else
        {
            g_g_pending = true;
            g_last_g_ms = now_ms;
        }
        return true;
    }
    if (shift_only(mods) && key == SDLK_g && !repeat)
    {
        g_g_pending = false;
        cursor_to_edge(true);
        return true;
    }
    if (g_g_pending)
        g_g_pending = false;

    // ---- Adjustable widgets (sliders) ----
    if (no_mods(mods) &&
        (key == SDLK_h || key == SDLK_l || key == SDLK_LEFT || key == SDLK_RIGHT))
    {
        const Entry *e = focused_entry();
        if (e && !e->is_list && e->adjustable)
        {
            g_adjust = (key == SDLK_l || key == SDLK_RIGHT) ? 1 : -1;
            return true;
        }
    }

    // ---- Movement ----
    if (no_mods(mods))
    {
        if (key == SDLK_j)
        {
            move_direction(3, false);
            return true;
        }
        if (key == SDLK_k)
        {
            move_direction(2, false);
            return true;
        }
        if (key == SDLK_h)
        {
            move_direction(0, false);
            return true;
        }
        if (key == SDLK_l)
        {
            // On a plain list `l` keeps its existing meaning (lyrics panel);
            // let the normal shortcut chain handle it. Grids use it for the
            // next column, and from other widgets it walks right.
            if (g_focus_list)
            {
                const Entry *list = find_entry(g_focus_list, true);
                if (!list || list->columns <= 1)
                {
                    // A neighbouring list pane to the right (playlist tracks)
                    // wins; otherwise go straight into the lyrics panel when
                    // it is open. This keeps `l` predictable on a busy page
                    // with many widgets between the list and the panel.
                    const Entry *right = list ? nearest_in_direction(*list, 1) : nullptr;
                    if (right && right->is_list)
                    {
                        set_focus(*right);
                        return true;
                    }
                    if (state.settings.lyrics_panel_open &&
                        scope_has_entries("lyrics"))
                    {
                        focus_first_in_scope("lyrics");
                        return true;
                    }
                    return false;
                }
            }
            move_direction(1, false);
            return true;
        }
        if (key == SDLK_TAB)
            return cycle_scope(1);
        if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && !repeat)
        {
            if (!focused_entry())
                return false;
            g_activation = true;
            return true;
        }
        if (shortcut_matches("row_menu", key, mods) && !repeat && g_focus_list)
        {
            g_menu_request = true;
            return true;
        }
    }
    if (shift_only(mods) && key == SDLK_TAB)
        return cycle_scope(-1);
    if (ctrl_only(mods))
    {
        if (key == SDLK_d)
        {
            move_direction(3, true);
            return true;
        }
        if (key == SDLK_u)
        {
            move_direction(2, true);
            return true;
        }
    }

    // ---- Row actions ----
    if (g_focus_list && !repeat)
    {
        // Cards in a grid have no per-row actions (like/radio/queue…); let
        // those keys fall through so they keep their normal meaning.
        const Entry *list = find_entry(g_focus_list, true);
        if (list && list->columns == 1)
        {
            const Action action = action_for_key(key, mods);
            if (action != Action::None)
            {
                g_action = action;
                return true;
            }
        }
    }
    return false;
}

} // namespace ui_kbd
