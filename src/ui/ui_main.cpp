#include "tasks.h"
#include "ui.h"
#include "ui_hero.h"
#include "ui_backdrop.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_layout.h"
#include "ui_notify.h"
#include "ui_theme.h"
#include "diagnostics.h"
#include "paths.h"
#include "mpvplayer.h"
#include "video_surface.h"
#include "ytdlp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

static TrackListPtr source_for_tab(AppState &state)
{
    switch (state.current_tab)
    {
    case Tab::Home:
        return strlen(state.search_buffer) > 0 ? std::atomic_load(&state.search_results)
                                               : std::atomic_load(&state.recommendations);
    case Tab::Downloads:
        return alias_of(state.downloaded_tracks);
    case Tab::Radio:
        return std::atomic_load(&state.radio_results);
    case Tab::Liked:
        return alias_of(state.liked_tracks);
    case Tab::History:
        // Display uses the snapshot taken on tab entry (see activate_tab);
        // the live vector keeps feeding playback order.
        if (state.history_view)
            return state.history_view;
        return alias_of(state.playback_history);
    default:
        return nullptr;
    }
}

static bool is_local_search_list(const AppState &state)
{
    return state.local_search_active &&
           state.current_tab == state.local_search_tab &&
           (state.current_tab == Tab::Downloads || state.current_tab == Tab::Liked);
}

static bool page_heading_for_state(const AppState &state, std::string &title,
                                   std::string &subtitle)
{
    title.clear();
    subtitle.clear();
    switch (state.current_tab)
    {
    case Tab::Home:
        if (!state.search_buffer[0])
            return false; // Home's section header carries the page identity.
        title = "Search";
        subtitle = "Your library + YouTube Music";
        return true;
    case Tab::Downloads:
        title = "Downloads";
        subtitle = "Your offline library";
        return true;
    case Tab::Radio:
        title = "Radio";
        subtitle = "Endless stations";
        return true;
    case Tab::Liked:
        title = "Liked";
        subtitle = "Songs you love";
        return true;
    case Tab::Playlists:
        title = "Playlists";
        subtitle = "Your playlists";
        return true;
    case Tab::YouTube:
        title = "YouTube Library";
        subtitle = "Your YouTube account";
        return true;
    case Tab::Albums:
        title = "Albums";
        return true;
    case Tab::Artists:
        title = "Artists";
        return true;
    case Tab::History:
        title = "History";
        subtitle = "Recently played";
        return true;
    case Tab::Stats:
        title = "Stats";
        subtitle = "Your listening, at a glance";
        return true;
    case Tab::Queue:
        title = "Up Next";
        subtitle = "Playback queue";
        return true;
    case Tab::Party:
        title = "Party";
        return true;
    case Tab::Podcasts:
        title = "Podcasts";
        subtitle = "Shows and episodes";
        return true;
    case Tab::Settings:
        title = "Settings";
        subtitle = "Make crossfade yours";
        return true;
    case Tab::Studio:
        title = "Studio";
        subtitle = "Songwriting";
        return true;
    default:
        return false;
    }
}

static std::string lower_copy(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return text;
}

static void sort_tracks_for_view(std::vector<Track> &tracks, int mode, const AppState &state)
{
    if (mode == 1)
    {
        std::stable_sort(tracks.begin(), tracks.end(), [](const Track &a, const Track &b) {
            return lower_copy(a.title) < lower_copy(b.title);
        });
    }
    else if (mode == 2)
    {
        std::stable_sort(tracks.begin(), tracks.end(), [](const Track &a, const Track &b) {
            const std::string aa = lower_copy(a.artist) + "\x1f" + lower_copy(a.title);
            const std::string bb = lower_copy(b.artist) + "\x1f" + lower_copy(b.title);
            return aa < bb;
        });
    }
    else if (mode == 3)
    {
        std::stable_sort(tracks.begin(), tracks.end(), [](const Track &a, const Track &b) {
            return a.duration_sec < b.duration_sec;
        });
    }
    else if (mode == 4)
    {
        std::stable_sort(tracks.begin(), tracks.end(), [&](const Track &a, const Track &b) {
            auto plays = [&](const Track &t) {
                auto it = state.play_counts.find(t.id);
                return it == state.play_counts.end() ? 0 : it->second;
            };
            return plays(a) > plays(b);
        });
    }
}

static bool search_chip(const char *label, bool active, float width = 0.0f)
{
    const UiMetrics &m = ui_m();
    const float h = m.control_h * 0.84f;
    const float radius = h * 0.5f;
    ImFont *font = g_ui_fonts.medium;
    const float base_fs = 16.5f;
    const float fs = base_fs * m.text_scale;
    if (width <= 0.0f)
        width = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label).x + m.space_4 * 1.9f;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##search_chip", ImVec2(width, h));
    const ui_kbd::ItemResult kb = ui_kbd::item(radius);
    const bool hovered = ImGui::IsItemHovered() || kb.focused;
    const bool clicked = ImGui::IsItemClicked() || kb.activated;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 pmax(pos.x + width, pos.y + h);
    const bool light = ui_theme_is_light();
    if (active)
    {
        dl->AddRectFilled(pos, pmax, ui_accent_u32(0.95f), radius);
        dl->AddRect(pos, pmax, IM_COL32(255, 255, 255, light ? 75 : 42), radius, 0, 1.0f);
    }
    else
    {
        dl->AddRectFilled(pos, pmax, ui_overlay_u32(hovered ? 0.075f : (light ? 0.035f : 0.030f)), radius);
        dl->AddRect(pos, pmax,
                    hovered ? ui_accent_u32(0.42f) : ui_with_alpha(ui_border_u32(), 0.72f),
                    radius, 0, 1.0f);
    }

    std::string text = ui_ellipsize(font, base_fs, label, std::max(1.0f, width - m.space_3 * 2.0f));
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text.c_str());
    const ImU32 col = active ? ui_col(ui_c().on_accent)
                             : (hovered ? ui_text_u32() : ui_text_dim_u32());
    dl->AddText(font, fs, ImVec2(pos.x + (width - ts.x) * 0.5f, pos.y + (h - ts.y) * 0.5f), col, text.c_str());
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return clicked;
}

// Recent searches are a compact, wrapping row of pills rather than a list of
// full-width buttons: clock icon, query text, and a subtle accent tint on
// hover. Width is shared with the layout pass so wrapping is measured, not
// guessed from the previous item's rect.
static float recent_search_chip_width(const std::string &label, float max_width)
{
    const UiMetrics &m = ui_m();
    const float pad_x = m.space_3;
    const float icon = 15.0f * m.layout_scale;
    const float gap = m.space_2;
    const float text = ui_measure_width(g_ui_fonts.body, 16.0f, label);
    // +1px slack: text_room is recomputed from rounded positions below, and a
    // hair under the measured width would needlessly ellipsize the last glyph.
    return std::min(pad_x * 2.0f + icon + gap + text + 1.0f, std::max(1.0f, max_width));
}

static bool recent_search_chip(const char *label, float max_width, float appear)
{
    const UiMetrics &m = ui_m();
    const float base = 16.0f;
    const float h = 32.0f * m.layout_scale;
    const float pad_x = m.space_3;
    const float icon = 15.0f * m.layout_scale;
    const float gap = m.space_2;
    const float width = recent_search_chip_width(label, max_width);

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##recent_search", ImVec2(width, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool clicked = ImGui::IsItemClicked();
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 pmax(pos.x + width, pos.y + h);
    const float rounding = h * 0.5f;
    dl->AddRectFilled(pos, pmax,
                      hovered ? ui_accent_u32(0.10f * appear)
                              : ui_overlay_u32(0.035f * appear),
                      rounding);
    dl->AddRect(pos, pmax,
                hovered ? ui_accent_u32(0.45f * appear)
                        : ui_with_alpha(ui_border_u32(), 0.85f * appear),
                rounding, 0, 1.0f);

    const float cy = pos.y + h * 0.5f;
    const float icon_cx = pos.x + pad_x + icon * 0.5f;
    ui_draw_icon(dl, UiIcon::History, ImVec2(icon_cx, cy), icon,
                 ui_with_alpha(hovered ? ui_accent_text_u32() : ui_text_muted_u32(), appear),
                 1.4f);

    const float text_x = icon_cx + icon * 0.5f + gap;
    const float text_room = std::max(1.0f, pmax.x - pad_x - text_x);
    const std::string draw = ui_ellipsize(g_ui_fonts.body, base, label, text_room);
    const ImVec2 ts =
        g_ui_fonts.body->CalcTextSizeA(base * m.text_scale, FLT_MAX, 0.0f, draw.c_str());
    dl->AddText(g_ui_fonts.body, base * m.text_scale, ImVec2(text_x, cy - ts.y * 0.5f),
                ui_with_alpha(hovered ? ui_text_u32() : ui_text_dim_u32(), appear),
                draw.c_str());
    return clicked;
}

static void draw_recent_searches(AppState &state)
{
    if (state.search_recent.empty())
        return;
    const UiMetrics &m = ui_m();

    // Replay a short stagger whenever Home reappears (or the user leaves and
    // returns to the feed). A gap in frame numbers means the section was not
    // drawn, so this resets naturally on tab changes and search exit.
    static uint64_t s_last_epoch = (uint64_t)-1;
    static double s_start = 0.0;
    const double now = ImGui::GetTime();
    if (s_last_epoch != ui_page_epoch() || s_start <= 0.0)
        s_start = now;
    s_last_epoch = ui_page_epoch();

    const bool animate = ui_animations_enabled();
    const double elapsed = now - s_start;
    if (animate && elapsed < 0.62)
        ui_anim_request();
    auto appear_at = [&](float delay) {
        if (!animate)
            return 1.0f;
        const float t = ((float)elapsed - delay) / 0.30f;
        return ui_anim_ease_out(std::min(std::max(t, 0.0f), 1.0f));
    };

    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();

    const float header_h = 30.0f * m.layout_scale;
    const float header_t = appear_at(0.0f);
    const float header_off = (1.0f - header_t) * ui_anim_offset(6.0f);
    ImGui::Dummy(ImVec2(avail, header_h));

    const float header_cy = origin.y + header_h * 0.5f + header_off;
    const float title_fs = 17.0f * m.text_scale;
    const char *title = "Recent searches";
    const ImVec2 title_ts =
        g_ui_fonts.semibold->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, title);
    dl->AddText(g_ui_fonts.semibold, title_fs, ImVec2(origin.x, header_cy - title_ts.y * 0.5f),
                ui_with_alpha(ui_text_u32(), header_t), title);

    // Right-aligned "Clear" text link.
    const float link_fs = 15.0f * m.text_scale;
    const char *clear_label = "Clear";
    const ImVec2 clear_ts =
        g_ui_fonts.body->CalcTextSizeA(link_fs, FLT_MAX, 0.0f, clear_label);
    const float link_pad = m.space_2;
    const float link_x = origin.x + avail - clear_ts.x - link_pad;
    ImGui::SetCursorScreenPos(ImVec2(link_x - link_pad * 0.5f, origin.y + header_off));
    ImGui::InvisibleButton("##clear_recent", ImVec2(clear_ts.x + link_pad, header_h));
    const bool clear_hovered = ImGui::IsItemHovered();
    const bool clear_clicked = ImGui::IsItemClicked();
    if (clear_hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddText(g_ui_fonts.body, link_fs, ImVec2(link_x, header_cy - clear_ts.y * 0.5f),
                ui_with_alpha(clear_hovered ? ui_text_u32() : ui_text_muted_u32(), header_t),
                clear_label);

    const float chip_h = 32.0f * m.layout_scale;
    const float gap_x = m.space_2;
    const float row_top = origin.y + header_h + m.space_1;

    // Single line: keep the chips that fit the current width and collapse the
    // rest into a compact "+N" chip, so narrow windows stay on one row.
    const size_t shown = std::min<size_t>(state.search_recent.size(), 10);
    std::vector<float> widths(shown);
    size_t fit = 0;
    float x = 0.0f;
    for (size_t i = 0; i < shown; ++i)
    {
        widths[i] = recent_search_chip_width(state.search_recent[i], avail);
        const float need = (fit > 0 ? gap_x : 0.0f) + widths[i];
        if (x + need > avail)
            break;
        x += need;
        fit = i + 1;
    }
    const size_t hidden = shown - fit;

    x = 0.0f;
    for (size_t i = 0; i < fit; ++i)
    {
        const float t = appear_at(0.06f + (float)i * 0.035f);
        const float off = (1.0f - t) * ui_anim_offset(10.0f);
        ImGui::SetCursorScreenPos(ImVec2(origin.x + x, row_top + off));
        ImGui::PushID((int)i);
        if (recent_search_chip(state.search_recent[i].c_str(), avail, t))
            ui_set_search(state, state.search_recent[i]);
        ImGui::PopID();
        x += widths[i] + gap_x;
    }

    if (hidden > 0 && x + gap_x <= avail)
    {
        // "+N" overflow chip: lists the hidden queries in a tooltip.
        char ovfl[32];
        std::snprintf(ovfl, sizeof(ovfl), "+%zu", hidden);
        const float fs = 16.0f * m.text_scale;
        const ImVec2 ts = g_ui_fonts.body->CalcTextSizeA(fs, FLT_MAX, 0.0f, ovfl);
        const float w = ts.x + m.space_3 * 2.0f;
        const float t = appear_at(0.06f + (float)fit * 0.035f);
        const float off = (1.0f - t) * ui_anim_offset(10.0f);
        const ImVec2 pos(origin.x + x + gap_x, row_top + off);
        ImGui::SetCursorScreenPos(pos);
        ImGui::PushID(9900);
        ImGui::InvisibleButton("##recent_overflow", ImVec2(w, chip_h));
        const bool hov = ImGui::IsItemHovered();
        if (hov)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopID();
        const ImVec2 pmax(pos.x + w, pos.y + chip_h);
        dl->AddRectFilled(pos, pmax, ui_overlay_u32((hov ? 0.065f : 0.035f) * t), chip_h * 0.5f);
        dl->AddRect(pos, pmax, ui_with_alpha(ui_border_u32(), 0.85f * t), chip_h * 0.5f, 0, 1.0f);
        dl->AddText(g_ui_fonts.body, fs, ImVec2(pos.x + (w - ts.x) * 0.5f, pos.y + (chip_h - ts.y) * 0.5f),
                    ui_with_alpha(ui_text_dim_u32(), t), ovfl);
        if (hov && ImGui::BeginTooltip())
        {
            for (size_t i = fit; i < shown; ++i)
                ImGui::BulletText("%s", state.search_recent[i].c_str());
            ImGui::EndTooltip();
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(origin.x, row_top + chip_h + m.space_4));

    if (clear_clicked)
    {
        state.search_recent.clear();
        save_search_recent(state.search_recent);
    }
}

// The two-request search page carries only a few album/artist rows (YouTube
// spends the rest of the page on podcasts and playlists). Opening one of
// those chips tops that shelf up once per query with a filtered fetch.
static void ensure_search_category(AppState &state, int filter)
{
    if ((filter != 1 && filter != 2) || state.search_buffer[0] == '\0')
        return;
    const int search_id = state.search_id.load();
    std::atomic<int> &fetched = filter == 1 ? state.search_albums_fetched_id
                                            : state.search_artists_fetched_id;
    if (fetched.load() == search_id)
        return;
    fetched.store(search_id);
    state.search_category_dirty.store(filter);
    state.search_loading.store(true);
    state.repaint_requested = true;
}

static void draw_search_chips(AppState &state)
{
    const UiMetrics &m = ui_m();
    static const char *labels[] = {"Songs", "Albums", "Artists", "Playlists"};
    const float gap = m.space_1;
    const float width = std::max(1.0f, (ImGui::GetContentRegionAvail().x - gap * 3.0f) / 4.0f);
    for (int i = 0; i < 4; ++i)
    {
        if (i > 0)
            ImGui::SameLine(0.0f, gap);
        ImGui::PushID(i);
        if (search_chip(labels[i], state.search_filter == i, width))
        {
            state.search_filter = i;
            ensure_search_category(state, i);
        }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0.0f, m.space_3));
}

static void draw_search_album_grid(AppState &state)
{
    const UiMetrics &m = ui_m();
    auto results = std::atomic_load(&state.search_album_results);
    if (!results || results->empty())
    {
        if (state.search_loading)
            ui_searching_state(UiIcon::Search, "Searching albums", "Looking across YouTube Music");
        else
            ui_empty_state(UiIcon::Album, "No albums found", "Try a different search");
        return;
    }

    const float gap = m.card_gap;
    const float available = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, (int)((available + gap) / (180.0f * m.layout_scale + gap)));
    cols = std::min(cols, 6);
    const float col_w = (available - gap * (cols - 1)) / cols;
    const float art = std::min(col_w, 210.0f * m.layout_scale);
    auto kbd_grid = ui_kbd::list_begin("search_albums", (int)results->size(),
                                       art + 96.0f * m.layout_scale, cols);

    for (int i = 0; i < (int)results->size(); ++i)
    {
        const AlbumSummary &album = (*results)[i];
        const int col = i % cols;
        if (col == 0 && i > 0)
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
        if (col > 0)
            ImGui::SameLine(0.0f, gap);

        ImGui::PushID(i);
        std::string meta = album.artist;
        if (!album.year.empty())
            meta += (meta.empty() ? "" : "  ·  ") + album.year;
        MediaCardResult r = ui_media_card("##search_album", album.title, meta,
                                          album.thumbnail_url, col_w, art, false, false,
                                          1.0f, i);
        if (r.clicked && !r.double_clicked)
            open_album_view(state, album.browse_id);
        if (r.right_clicked)
            ImGui::OpenPopup("##search_album_ctx");
        if (ImGui::BeginPopup("##search_album_ctx"))
        {
            if (ImGui::MenuItem("Open album"))
                open_album_view(state, album.browse_id);
            if (!is_album_saved(state, album.browse_id) && ImGui::MenuItem("Save album"))
            {
                SavedAlbum a;
                a.browse_id = album.browse_id;
                a.title = album.title;
                a.artist = album.artist;
                a.year = album.year;
                a.thumbnail_url = album.thumbnail_url;
                save_album(state, a);
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
}

static void draw_search_artist_grid(AppState &state)
{
    const UiMetrics &m = ui_m();
    auto results = std::atomic_load(&state.search_artist_results);
    if (!results || results->empty())
    {
        if (state.search_loading)
            ui_searching_state(UiIcon::Search, "Searching artists", "Looking across YouTube Music");
        else
            ui_empty_state(UiIcon::Artist, "No artists found", "Try a different name");
        return;
    }

    const float gap = m.card_gap;
    const float available = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, (int)((available + gap) / (150.0f * m.layout_scale + gap)));
    cols = std::min(cols, 6);
    const float col_w = (available - gap * (cols - 1)) / cols;
    const float art = std::min(col_w, 190.0f * m.layout_scale);
    auto kbd_grid = ui_kbd::list_begin("search_artists", (int)results->size(),
                                       art + 96.0f * m.layout_scale, cols);

    for (int i = 0; i < (int)results->size(); ++i)
    {
        const ArtistSummary &artist = (*results)[i];
        const int col = i % cols;
        if (col == 0 && i > 0)
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
        if (col > 0)
            ImGui::SameLine(0.0f, gap);

        ImGui::PushID(i);
        MediaCardResult r = ui_media_card("##search_artist", artist.name,
                                          artist.subscribers.empty() ? "Artist" : artist.subscribers,
                                          artist.thumbnail_url, col_w, art, true, false,
                                          1.0f, i);
        if (r.clicked && !r.double_clicked)
            open_artist_view(state, artist.browse_id, artist.name);
        if (r.right_clicked)
            ImGui::OpenPopup("##search_artist_ctx");
        if (ImGui::BeginPopup("##search_artist_ctx"))
        {
            if (ImGui::MenuItem("Open artist"))
                open_artist_view(state, artist.browse_id, artist.name);
            if (!is_artist_saved(state, artist.browse_id) && ImGui::MenuItem("Save artist"))
            {
                SavedArtist a;
                a.browse_id = artist.browse_id;
                a.name = artist.name;
                a.thumbnail_url = artist.thumbnail_url;
                a.subscribers = artist.subscribers;
                save_artist(state, a);
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
}

static void draw_search_playlist_grid(AppState &state)
{
    const UiMetrics &m = ui_m();
    const std::string query = lower_copy(std::string(state.search_buffer));
    std::vector<int> matches;
    for (int i = 0; i < (int)state.playlists.size(); ++i)
        if (lower_copy(state.playlists[i].name).find(query) != std::string::npos)
            matches.push_back(i);

    if (matches.empty())
    {
        ui_empty_state(UiIcon::Playlist, "No playlists found", "Try a different name");
        return;
    }

    const float gap = m.card_gap;
    const float available = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, (int)((available + gap) / (180.0f * m.layout_scale + gap)));
    cols = std::min(cols, 6);
    const float col_w = (available - gap * (cols - 1)) / cols;
    const float art = std::min(col_w, 210.0f * m.layout_scale);
    auto kbd_grid = ui_kbd::list_begin("search_playlists", (int)matches.size(),
                                       art + 96.0f * m.layout_scale, cols);

    for (int n = 0; n < (int)matches.size(); ++n)
    {
        const int pi = matches[n];
        const Playlist &pl = state.playlists[pi];
        const int col = n % cols;
        if (col == 0 && n > 0)
            ImGui::Dummy(ImVec2(0.0f, m.space_1));
        if (col > 0)
            ImGui::SameLine(0.0f, gap);

        ImGui::PushID(pi);
        std::string meta = std::to_string(pl.tracks.size()) + (pl.tracks.size() == 1 ? " track" : " tracks");
        const std::string total = ui_format_duration(ui_tracks_duration(pl.tracks));
        if (!total.empty())
            meta += "  \xC2\xB7  " + total;
        MediaCardResult r = ui_media_card("##search_playlist", pl.name, meta, "", col_w, art,
                                          false, false, 1.0f, n);
        if (r.clicked && !r.double_clicked)
        {
            state.playlists_youtube_id.clear();
            state.selected_playlist_index = pi;
            ui_activate_tab(state, Tab::Playlists);
        }
        ImGui::PopID();
    }
}

// ----------------------------------------------------------------------
// Library list pages (Liked / Downloads / History)
// ----------------------------------------------------------------------
// These three tabs share the Radio/Stats motion design: one start stamp
// drives a hero-card pop, staggered chips and section fades, and in_view()
// keeps anything below the fold from animating until it scrolls in.
static float ll_clamp01f(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

using ListPageAnim = UiPageAnim;


// A small outlined pill for hero metadata ("N tracks", total duration).

// Radio-style hero band for the Liked / Downloads / History tabs: accent art
// tile with a soft glow, micro label, big title, meta chips and actions.
// Returns true when the user asked to clear history.
static bool draw_list_hero(AppState &state, const std::vector<Track> &tracks,
                           bool liked, bool downloads, bool history, const ListPageAnim &anim)
{
    const char *eyebrow = liked ? "YOUR LIBRARY" : downloads ? "OFFLINE" : "TIMELINE";
    const char *title = liked ? "Liked Songs" : downloads ? "Downloaded Songs" : "Recently Played";
    const char *sub = liked ? "Songs you love, one place"
                           : downloads ? "Stored on this device"
                                       : "Everything you've played, newest first";
    const UiIcon fallback = liked ? UiIcon::Heart
                                  : downloads ? UiIcon::Download : UiIcon::History;
    const std::string cover = tracks.empty() ? std::string() : tracks.front().thumbnail_url;

    std::vector<UiHeroChip> chips;
    const int n = (int)tracks.size();
    chips.push_back({std::to_string(n) + (n == 1 ? " TRACK" : " TRACKS"), false});
    const int total_sec = ui_tracks_duration(tracks);
    if (total_sec > 0)
        chips.push_back({ui_format_duration(total_sec), false});
    if (n > 0 && !tracks[0].artist.empty())
    {
        std::string latest = tracks[0].artist;
        if (history)
            latest = "LATEST \xC2\xB7 " + latest;
        chips.push_back({latest, false});
    }

    std::vector<UiHeroAction> actions;
    const int play_index = (int)actions.size();
    actions.push_back({"Play all", UiIcon::Play, true, !tracks.empty(), "Play"});
    int shuffle_index = -1;
    if ((int)tracks.size() > 1)
    {
        shuffle_index = (int)actions.size();
        actions.push_back({"Shuffle", UiIcon::Shuffle, false, true, "Mix"});
    }
    int clear_index = -1;
    if (history)
    {
        clear_index = (int)actions.size();
        actions.push_back({"Clear history", UiIcon::Close, false, true, "Clear"});
    }
    int export_index = -1;
    if (downloads && !tracks.empty())
    {
        export_index = (int)actions.size();
        actions.push_back({"Export MP3s", UiIcon::Download, false, true, "MP3"});
    }

    const char *scope = liked ? "liked" : downloads ? "downloads" : "history";
    const int clicked = ui_hero(eyebrow, title, sub, cover, fallback, scope,
                                chips, actions, anim, false,
                                state.settings.hero_backdrop,
                                state.settings.hero_backdrop_strength);

    // -1 means "nothing clicked"; every index below is -1 when that action
    // was not added, so never compare against the sentinel.
    if (clicked < 0)
        return false;
    if (clicked == clear_index)
        return true;
    if (clicked == play_index && !tracks.empty())
        ui_play_track(state, tracks[0], 0);
    else if (clicked == shuffle_index && !tracks.empty())
    {
        const int pick = (int)((double)rand() / ((double)RAND_MAX + 1.0) *
                               (double)tracks.size());
        ui_play_track(state, tracks[std::min(pick, (int)tracks.size() - 1)], -1);
    }
    else if (clicked == export_index && !tracks.empty())
    {
        open_playlist_mp3_export(state, "Downloads", tracks);
    }
    return false;
}

// Search "Top result": the same hero band Radio / Liked / Downloads / Podcasts
// use, so the search page reads like every other page. The card itself comes
// from YouTube's intent match, validated by src/app/search_top.cpp.
static void draw_search_hero(AppState &state, const std::vector<Track> &tracks,
                             int result_count, const ListPageAnim &anim)
{
    auto top = std::atomic_load(&state.search_top);
    if (!top || top->kind == TopKind::None)
        return;

    const char *kind = top->kind == TopKind::Artist ? "ARTIST"
                       : top->kind == TopKind::Album ? "ALBUM"
                       : (top->video ? "VIDEO" : "SONG");
    const UiIcon fallback = top->kind == TopKind::Artist ? UiIcon::Artist
                            : top->kind == TopKind::Album ? UiIcon::Album
                                                          : UiIcon::Play;

    std::string subtitle;
    if (top->kind == TopKind::Artist)
    {
        subtitle = top->subscribers.empty() ? std::string("Artist")
                                            : top->subscribers + " monthly listeners";
    }
    else if (!top->artist.empty() && !top->album.empty() &&
             top->kind == TopKind::Song)
        subtitle = top->artist + "  \xC2\xB7  " + top->album;
    else
        subtitle = top->artist.empty() ? top->title : top->artist;

    std::vector<UiHeroChip> chips;
    chips.push_back({kind, true});
    if (!top->duration.empty())
        chips.push_back({top->duration, false});
    else if (!top->year.empty())
        chips.push_back({top->year, false});
    if (top->kind == TopKind::Album && top->track_count > 0)
        chips.push_back({std::to_string(top->track_count) +
                             (top->track_count == 1 ? " TRACK" : " TRACKS"),
                         false});
    if (top->kind == TopKind::Artist && !top->subscribers.empty())
        chips.push_back({top->subscribers + " LISTENERS", false});
    if (result_count > 0)
        chips.push_back({std::to_string(result_count) +
                             (result_count == 1 ? " RESULT" : " RESULTS"),
                         false});

    std::vector<UiHeroAction> actions;
    int play_index = -1;
    int open_index = -1;
    int artist_index = -1;
    if (top->kind == TopKind::Song)
    {
        play_index = (int)actions.size();
        actions.push_back({"Play", UiIcon::Play, true, !top->id.empty(), "Play"});
    }
    else if (top->kind == TopKind::Album)
    {
        open_index = (int)actions.size();
        actions.push_back({"Open album", UiIcon::Album, true, !top->id.empty(), "Album"});
    }
    else
    {
        open_index = (int)actions.size();
        actions.push_back({"Open artist", UiIcon::Artist, true, !top->id.empty(), "Artist"});
    }
    if (top->kind != TopKind::Artist && !top->artist_id.empty())
    {
        artist_index = (int)actions.size();
        actions.push_back({"View artist", UiIcon::Artist, false, true, "Artist"});
    }

    const int clicked = ui_hero("TOP RESULT", top->title, subtitle, top->thumbnail_url,
                                fallback, "search_top", chips, actions, anim, false,
                                state.settings.hero_backdrop,
                                state.settings.hero_backdrop_strength);
    if (clicked < 0)
        return;

    if (clicked == play_index)
    {
        Track track;
        track.id = top->id;
        track.title = top->title;
        track.artist = top->artist;
        track.artist_id = top->artist_id;
        track.album = top->album;
        track.album_id = top->album_id;
        track.thumbnail_url = top->thumbnail_url;
        track.duration_sec = top->duration_sec;
        int index = -1;
        for (size_t i = 0; i < tracks.size(); ++i)
        {
            if (tracks[i].id != top->id)
                continue;
            track = tracks[i]; // play the list row: full metadata + neighbours
            index = (int)i;
            break;
        }
        ui_play_track(state, track, index);
    }
    else if (clicked == open_index && top->kind == TopKind::Album)
    {
        open_album_view(state, top->id);
    }
    else if (clicked == open_index && top->kind == TopKind::Artist)
    {
        open_artist_view(state, top->id, top->title);
    }
    else if (clicked == artist_index && !top->artist_id.empty())
    {
        open_artist_view(state, top->artist_id, top->artist);
    }
}

// Guest Home landing. Without an account the recommendation feed stays empty,
// so the page would otherwise only be a sign-in prompt. The search field is
// the content here: centred in both axes, with the sign-in path kept as one
// quiet button underneath.
static void draw_guest_home_landing(AppState &state)
{
    const UiMetrics &m = ui_m();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float field_w = std::min(std::max(avail.x, 1.0f), 620.0f * m.layout_scale);
    const float field_h = std::max(m.control_h, 46.0f * m.layout_scale);
    const char *hint = "You're browsing as a guest.";
    const ImVec2 hint_ts = ImGui::CalcTextSize(hint);
    const char *hint2 = "Search works; sign in to see YouTube's feed.";
    const ImVec2 hint2_ts = ImGui::CalcTextSize(hint2);
    const char *sign_in = "Sign in";
    const ImVec2 sign_ts = ImGui::CalcTextSize(sign_in);
    const ImVec2 sign_btn(std::max(sign_ts.x + m.space_6, m.control_h * 2.0f),
                          m.control_h);
    const float line_gap = m.space_1 + 2.0f * m.layout_scale;
    const float block_h = field_h + m.space_4 + hint_ts.y + line_gap + hint2_ts.y +
                          m.space_3 + sign_btn.y;
    const float y0 = start.y + std::max(m.space_4, (avail.y - block_h) * 0.5f);

    ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - field_w) * 0.5f, y0));
    ui_home_search_field(state, field_w);

    const float hint_y = y0 + field_h + m.space_4;
    ImGui::SetCursorScreenPos(ImVec2(start.x + (avail.x - hint_ts.x) * 0.5f, hint_y));
    ImGui::TextColored(ui_c().text_muted, "%s", hint);
    ImGui::SetCursorScreenPos(
        ImVec2(start.x + (avail.x - hint2_ts.x) * 0.5f, hint_y + hint_ts.y + line_gap));
    ImGui::TextColored(ui_c().text_dim, "%s", hint2);

    ImGui::SetCursorScreenPos(
        ImVec2(start.x + (avail.x - sign_btn.x) * 0.5f,
               hint_y + hint_ts.y + line_gap + hint2_ts.y + m.space_3));
    if (ui_ghost_button(sign_in, sign_btn))
    {
        state.settings_focus_auth = true;
        ui_activate_tab(state, Tab::Settings);
        state.repaint_requested = true;
    }
}


// ----------------------------------------------------------------------
// Downloads page
// ----------------------------------------------------------------------
namespace
{
struct DownloadFileMeta
{
    std::string path;
    uintmax_t bytes = 0;
    bool has_size = false;
    long long mtime = 0;
    bool has_mtime = false;
    std::string format;
};

std::unordered_map<std::string, DownloadFileMeta> s_download_meta;
uint64_t s_download_meta_sig = 0;
bool s_download_meta_ready = false;

uint64_t downloads_hash_mix(uint64_t h, const std::string &text)
{
    for (unsigned char c : text)
    {
        h ^= (uint64_t)c;
        h *= 1099511628211ull;
    }
    h ^= 0xffu;
    h *= 1099511628211ull;
    return h;
}

uint64_t downloads_meta_signature(const std::vector<Track> &tracks)
{
    uint64_t h = 1469598103934665603ull;
    h = downloads_hash_mix(h, std::to_string(tracks.size()));
    for (const Track &t : tracks)
    {
        h = downloads_hash_mix(h, t.id);
        h = downloads_hash_mix(h, t.url);
        h = downloads_hash_mix(h, t.is_video ? "1" : "0");
    }
    return h;
}

std::string downloads_track_path(const Track &t)
{
    if (!t.url.empty())
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(t.url, ec))
            return t.url;
    }
    if (!t.id.empty())
        return find_cached_audio_path(t.id);
    return "";
}

void downloads_refresh_meta(const std::vector<Track> &tracks)
{
    const uint64_t sig = downloads_meta_signature(tracks);
    if (s_download_meta_ready && sig == s_download_meta_sig)
        return;
    s_download_meta_ready = true;
    s_download_meta_sig = sig;
    s_download_meta.clear();
    for (const Track &t : tracks)
    {
        DownloadFileMeta meta;
        meta.path = downloads_track_path(t);
        if (!meta.path.empty())
        {
            std::error_code ec;
            const uintmax_t size = std::filesystem::file_size(meta.path, ec);
            if (!ec)
            {
                meta.bytes = size;
                meta.has_size = true;
            }
            ec.clear();
            const auto mt = std::filesystem::last_write_time(meta.path, ec);
            if (!ec)
            {
                meta.mtime = (long long)std::chrono::duration_cast<std::chrono::seconds>(
                                 mt.time_since_epoch())
                                 .count();
                meta.has_mtime = true;
            }
            const size_t slash = meta.path.find_last_of("/\\");
            const size_t dot = meta.path.find_last_of('.');
            if (dot != std::string::npos &&
                (slash == std::string::npos || dot > slash))
            {
                meta.format = meta.path.substr(dot + 1);
                for (char &c : meta.format)
                    c = (char)std::toupper((unsigned char)c);
            }
        }
        s_download_meta[t.id] = std::move(meta);
    }
}

float downloads_pill_width(const char *label, float height, const UiMetrics &m)
{
    const float text_w =
        (label && label[0])
            ? g_ui_fonts.medium->CalcTextSizeA(16.0f * m.text_scale, FLT_MAX, 0.0f, label).x
            : 0.0f;
    return 15.0f * m.layout_scale +
           (text_w > 0.0f ? 8.0f * m.layout_scale + text_w : 0.0f) +
           height * 0.9f;
}

std::string downloads_fmt_total(int secs)
{
    if (secs <= 0)
        return {};
    const int h = secs / 3600;
    const int m = (secs / 60) % 60;
    const int s = secs % 60;
    char buf[32];
    if (h > 0)
    {
        if (m > 0)
            std::snprintf(buf, sizeof(buf), "%dh %dm", h, m);
        else
            std::snprintf(buf, sizeof(buf), "%dh", h);
    }
    else if (m > 0)
        std::snprintf(buf, sizeof(buf), "%dm", m);
    else
        std::snprintf(buf, sizeof(buf), "%ds", s);
    return buf;
}

std::string downloads_fmt_size(uintmax_t bytes)
{
    char buf[40];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        std::snprintf(buf, sizeof(buf), "%.1f GB", (double)bytes / 1073741824.0);
    else if (bytes >= 100ULL * 1024ULL * 1024ULL)
        std::snprintf(buf, sizeof(buf), "%.0f MB", (double)bytes / 1048576.0);
    else if (bytes >= 1024ULL * 1024ULL)
        std::snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / 1048576.0);
    else if (bytes >= 1024ULL)
        std::snprintf(buf, sizeof(buf), "%.1f KB", (double)bytes / 1024.0);
    else
        std::snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    return buf;
}

bool downloads_matches(const Track &t, const std::string &q_lower)
{
    if (q_lower.empty())
        return true;
    auto contains = [&](const std::string &text) {
        return lower_copy(text).find(q_lower) != std::string::npos;
    };
    return contains(t.title) || contains(t.artist) || contains(t.album) ||
           lower_copy(t.id).find(q_lower) != std::string::npos;
}

struct DownloadsLayout
{
    bool show_size = false;
    float full_w = 0.0f;
    float row_pad_x = 0.0f;
    float rank_w = 0.0f;
    float index_x = 0.0f;
    float art = 0.0f;
    float art_x = 0.0f;
    float text_gap = 0.0f;
    float text_x = 0.0f;
    float text_w = 1.0f;
    float title_base = 0.0f;
    float meta_base = 0.0f;
    float title_line = 0.0f;
    float meta_line = 0.0f;
    float inner_gap = 0.0f;
    float row_h = 0.0f;
    float pitch = 0.0f;
    float more_w = 0.0f;
    float more_x = 0.0f;
    float plays_w = 0.0f;
    float plays_right = 0.0f;
    float size_w = 0.0f;
    float size_right = 0.0f;
    float size_x = 0.0f;
    float time_w = 0.0f;
    float time_x = 0.0f;
    float time_right = 0.0f;
    float action_btn = 0.0f;
    float action_gap = 0.0f;
    float actions_w = 0.0f;
    float actions_left = 0.0f;
    float actions_right = 0.0f;
};

DownloadsLayout compute_downloads_layout(float full_w, bool show_size, const UiMetrics &m)
{
    DownloadsLayout q;
    q.show_size = show_size;
    q.full_w = std::max(1.0f, full_w);
    q.row_pad_x = 10.0f * m.layout_scale;
    q.rank_w = 30.0f * m.layout_scale;
    q.index_x = q.row_pad_x + q.rank_w * 0.5f;
    q.art = ui_elem("list_thumb", 44.0f);
    q.art_x = q.row_pad_x + q.rank_w;
    q.text_gap = m.space_3;
    q.text_x = q.art_x + q.art + q.text_gap;
    q.title_base = 22.0f * ui_elem_mult("list_title");
    q.meta_base = 16.5f * ui_elem_mult("list_meta");
    q.title_line = q.title_base * m.text_scale * 1.22f;
    q.meta_line = q.meta_base * m.text_scale * 1.24f;
    q.inner_gap = m.space_1;
    const float pad_y = ui_elem("list_row", 7.0f);
    q.row_h = std::max(q.art, q.title_line + q.inner_gap + q.meta_line) + pad_y * 2.0f;
    q.pitch = q.row_h + m.row_gap;
    q.more_w = 32.0f * m.layout_scale;
    q.more_x = q.full_w - q.row_pad_x - q.more_w;
    q.time_w = 56.0f * m.layout_scale;
    q.time_right = q.more_x - m.space_2;
    q.time_x = q.time_right - q.time_w;
    q.size_w = show_size ? 72.0f * m.layout_scale : 0.0f;
    q.size_right = show_size ? q.time_x - m.space_3 : q.time_x;
    q.size_x = q.size_right - q.size_w;
    q.plays_w = 54.0f * m.layout_scale;
    q.plays_right = show_size ? q.size_x - m.space_3 : q.time_x - m.space_3;
    q.action_btn = 30.0f * m.layout_scale;
    q.action_gap = 2.0f * m.layout_scale;
    q.actions_w = q.action_btn * 3.0f + q.action_gap * 2.0f;
    q.actions_right = q.time_x - m.space_3;
    q.actions_left = q.actions_right - q.actions_w;
    const float plays_x = q.plays_right - q.plays_w;
    const float reserve_left = std::min(plays_x, q.actions_left);
    q.text_w = std::max(1.0f, reserve_left - m.space_3 - q.text_x);
    return q;
}

void draw_downloads_column_labels(float avail, const DownloadsLayout &ql,
                                  const UiMetrics &m)
{
    const float h = 18.0f * m.layout_scale;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float fs = 12.0f * m.text_scale;
    ImFont *font = g_ui_fonts.medium;
    const ImU32 col = ui_with_alpha(ui_text_dim_u32(), 0.95f);
    auto label_left = [&](const char *text, float x) {
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs, ImVec2(origin.x + x, origin.y + (h - sz.y) * 0.5f),
                    col, text);
    };
    auto label_right = [&](const char *text, float x) {
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs, ImVec2(origin.x + x - sz.x, origin.y + (h - sz.y) * 0.5f),
                    col, text);
    };
    {
        const char *text = "#";
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
        dl->AddText(font, fs,
                    ImVec2(origin.x + ql.index_x - sz.x * 0.5f,
                           origin.y + (h - sz.y) * 0.5f),
                    col, text);
    }
    label_left("TRACK", ql.text_x);
    label_right("PLAYS", ql.plays_right);
    if (ql.show_size)
        label_right("SIZE", ql.size_right);
    label_right("TIME", ql.time_right);
    ImGui::Dummy(ImVec2(avail, h + m.space_1));
}

void draw_downloads_empty_state(const char *title, const char *hint)
{
    const UiMetrics &m = ui_m();
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float box_h = std::clamp(ImGui::GetContentRegionAvail().y,
                                   190.0f * m.layout_scale,
                                   300.0f * m.layout_scale);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(avail, box_h));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 centre(origin.x + avail * 0.5f, origin.y + box_h * 0.34f);
    const float badge_r = 30.0f * m.layout_scale;
    const bool light = ui_theme_is_light();
    dl->AddCircleFilled(centre, badge_r,
                        ui_overlay_u32(light ? 0.045f : 0.040f), 40);
    dl->AddCircleFilled(centre, badge_r, ui_accent_u32(0.045f), 40);
    dl->AddCircle(centre, badge_r, ui_with_alpha(ui_border_u32(), 0.72f), 40, 1.0f);
    ui_draw_icon(dl, UiIcon::Download, centre, 26.0f * m.layout_scale,
                 ui_with_alpha(ui_text_muted_u32(), 0.95f), 1.5f);

    const float title_fs = 20.0f * m.text_scale;
    const ImVec2 ts = g_ui_fonts.medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, title);
    const float title_y = centre.y + badge_r + m.space_3;
    dl->AddText(g_ui_fonts.medium, title_fs,
                ImVec2(centre.x - ts.x * 0.5f, title_y),
                ui_with_alpha(ui_text_dim_u32(), 0.98f), title);

    const float hint_fs = 16.0f * m.text_scale;
    const std::string hint_draw =
        ui_ellipsize(g_ui_fonts.body, 16.0f, hint, std::max(40.0f, avail - m.space_4 * 2.0f));
    const ImVec2 hs = g_ui_fonts.body->CalcTextSizeA(hint_fs, FLT_MAX, 0.0f, hint_draw.c_str());
    dl->AddText(g_ui_fonts.body, hint_fs,
                ImVec2(centre.x - hs.x * 0.5f, title_y + ts.y + m.space_1),
                ui_text_muted_u32(), hint_draw.c_str());
}
} // namespace

static void draw_downloads_page(AppState &state)
{
    const UiMetrics &m = ui_m();
    downloads_refresh_meta(state.downloaded_tracks);

    if (state.selection_context != "downloads")
    {
        state.selected_track_ids.clear();
        state.selection_anchor.clear();
        state.selection_context = "downloads";
    }

    static char s_downloads_filter[128] = "";
    static std::string s_filter_applied;
    const std::string filter_now(s_downloads_filter);
    if (filter_now != s_filter_applied)
    {
        s_filter_applied = filter_now;
        ui_scroll_to_top();
    }

    std::string filter_lower = filter_now;
    while (!filter_lower.empty() &&
           std::isspace((unsigned char)filter_lower.front()))
        filter_lower.erase(filter_lower.begin());
    while (!filter_lower.empty() &&
           std::isspace((unsigned char)filter_lower.back()))
        filter_lower.pop_back();
    filter_lower = lower_copy(filter_lower);

    std::vector<Track> work;
    if (is_local_search_list(state))
        work = state.local_search_results;
    else
        work = state.downloaded_tracks;
    if (!filter_lower.empty())
        work.erase(std::remove_if(work.begin(), work.end(),
                                  [&](const Track &t) {
                                      return !downloads_matches(t, filter_lower);
                                  }),
                   work.end());

    const int sort_mode = std::clamp(state.downloads_sort, 0, 4);
    static const char *const kSortItems[5] = {
        "Recently downloaded", "Title", "Artist", "Size", "Plays"};
    static const UiIcon kSortIcons[5] = {
        UiIcon::History, UiIcon::Lyrics, UiIcon::Artist, UiIcon::Download,
        UiIcon::Stats};
    const DownloadFileMeta kEmptyMeta;
    auto meta_of = [&](const Track &t) -> const DownloadFileMeta & {
        auto it = s_download_meta.find(t.id);
        return it == s_download_meta.end() ? kEmptyMeta : it->second;
    };
    switch (sort_mode)
    {
    case 0:
        std::stable_sort(work.begin(), work.end(), [&](const Track &a, const Track &b) {
            const DownloadFileMeta &ma = meta_of(a);
            const DownloadFileMeta &mb = meta_of(b);
            if (ma.has_mtime != mb.has_mtime)
                return ma.has_mtime;
            if (ma.has_mtime && ma.mtime != mb.mtime)
                return ma.mtime > mb.mtime;
            return false;
        });
        break;
    case 1:
        std::stable_sort(work.begin(), work.end(), [](const Track &a, const Track &b) {
            return lower_copy(a.title) < lower_copy(b.title);
        });
        break;
    case 2:
        std::stable_sort(work.begin(), work.end(), [](const Track &a, const Track &b) {
            const std::string aa = lower_copy(a.artist) + "\x1f" + lower_copy(a.title);
            const std::string bb = lower_copy(b.artist) + "\x1f" + lower_copy(b.title);
            return aa < bb;
        });
        break;
    case 3:
        std::stable_sort(work.begin(), work.end(), [&](const Track &a, const Track &b) {
            const DownloadFileMeta &ma = meta_of(a);
            const DownloadFileMeta &mb = meta_of(b);
            if (ma.has_size != mb.has_size)
                return ma.has_size;
            if (ma.bytes != mb.bytes)
                return ma.bytes > mb.bytes;
            return false;
        });
        break;
    case 4:
        std::stable_sort(work.begin(), work.end(), [&](const Track &a, const Track &b) {
            return play_count_for(state, a.id) > play_count_for(state, b.id);
        });
        break;
    default:
        break;
    }

    const int count = (int)work.size();
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);

    if (state.downloaded_tracks.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
        draw_downloads_empty_state("No offline tracks yet",
                                   "Right-click a track and choose Download to keep it offline.");
        ui_draw_scroll_edge_fades(0.0f);
        return;
    }

    bool any_size = false;
    for (const Track &t : state.downloaded_tracks)
    {
        if (meta_of(t).has_size)
        {
            any_size = true;
            break;
        }
    }
    const DownloadsLayout ql = compute_downloads_layout(avail, any_size, m);

    // ---- Summary stats + actions bar (matches Up Next) ----
    {
        const int total_sec = ui_tracks_duration(work);
        uintmax_t total_bytes = 0;
        bool have_bytes = false;
        for (const Track &t : work)
        {
            const DownloadFileMeta &meta = meta_of(t);
            if (meta.has_size)
            {
                total_bytes += meta.bytes;
                have_bytes = true;
            }
        }
        std::string meta_txt =
            std::to_string(count) + (count == 1 ? " track" : " tracks");
        const std::string dur_txt = downloads_fmt_total(total_sec);
        if (!dur_txt.empty())
            meta_txt += "  \xC2\xB7  " + dur_txt;
        if (have_bytes)
            meta_txt += "  \xC2\xB7  " + downloads_fmt_size(total_bytes);

        const float pill_h = 32.0f * m.layout_scale;
        const float gap = m.space_2;
        const float w_play = downloads_pill_width("Play", pill_h, m);
        const float w_shuffle = downloads_pill_width("Shuffle", pill_h, m);
        const float w_folder = downloads_pill_width("Open folder", pill_h, m);
        const float aw = w_play + gap + w_shuffle + gap + w_folder;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const float meta_fs = 15.0f * m.text_scale;
        const float max_meta_w = std::max(40.0f, avail - aw - m.space_4);
        const std::string meta_draw =
            ui_ellipsize(g_ui_fonts.body, 15.0f, meta_txt, max_meta_w);
        const ImVec2 meta_sz = g_ui_fonts.body->CalcTextSizeA(
            meta_fs, FLT_MAX, 0.0f, meta_draw.c_str());
        dl->AddText(g_ui_fonts.body, meta_fs,
                    ImVec2(origin.x, origin.y + (pill_h - meta_sz.y) * 0.5f),
                    ui_with_alpha(ui_text_dim_u32(), 0.90f), meta_draw.c_str());

        float ax = origin.x + avail - aw;
        bool play_clicked = false;
        bool shuffle_clicked = false;
        bool folder_clicked = false;
        if (ui_pill_button("downloads_play", "Play", UiIcon::Play,
                           ImVec2(ax, origin.y), ImVec2(w_play, pill_h), true, 1.0f,
                           !work.empty()))
            play_clicked = true;
        ax += w_play + gap;
        if (ui_pill_button("downloads_shuffle", "Shuffle", UiIcon::Shuffle,
                           ImVec2(ax, origin.y), ImVec2(w_shuffle, pill_h), false, 1.0f,
                           work.size() > 1))
            shuffle_clicked = true;
        ax += w_shuffle + gap;
        if (ui_pill_button("downloads_open_folder", "Open folder", UiIcon::Folder,
                           ImVec2(ax, origin.y), ImVec2(w_folder, pill_h), false, 1.0f,
                           true))
            folder_clicked = true;
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + pill_h));
        ImGui::Dummy(ImVec2(avail, m.space_1));

        if (play_clicked && !work.empty())
            ui_play_track(state, work.front(), 0);
        if (shuffle_clicked && work.size() > 1)
        {
            static std::mt19937 rng((unsigned)std::chrono::steady_clock::now()
                                        .time_since_epoch()
                                        .count());
            const int pick = (int)(rng() % work.size());
            ui_play_track(state, work[(size_t)pick], pick);
        }
        if (folder_clicked)
        {
            const std::string dir = p100_config_path("audio_cache");
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            diagnostics::open_folder(dir);
        }
    }

    // ---- Compact local filter + sort control ----
    {
        const float field_h = 32.0f * m.layout_scale;
        const float pill_r = field_h * 0.5f;
        const ImVec2 row_origin = ImGui::GetCursorScreenPos();

        std::string sort_label = std::string("Sort: ") + kSortItems[sort_mode];
        float sort_w = 0.0f;
        for (int i = 0; i < 5; ++i)
        {
            const std::string candidate = std::string("Sort: ") + kSortItems[i];
            sort_w = std::max(sort_w, downloads_pill_width(candidate.c_str(), field_h, m));
        }
        const float sort_x = row_origin.x + avail - sort_w;

        // Optional live match count beside the filter pill.
        const bool query_active = s_downloads_filter[0] != '\0';
        std::string match_txt;
        float match_w = 0.0f;
        const float match_fs = 14.5f * m.text_scale;
        if (query_active)
        {
            match_txt = std::to_string(count) + (count == 1 ? " match" : " matches");
            const ImVec2 msz = g_ui_fonts.body->CalcTextSizeA(
                match_fs, FLT_MAX, 0.0f, match_txt.c_str());
            match_w = msz.x + m.space_2;
        }

        const float desired_filter =
            std::clamp(avail * 0.38f, 240.0f * m.layout_scale,
                       300.0f * m.layout_scale);
        const float max_filter =
            std::max(120.0f * m.layout_scale,
                     avail - sort_w - m.space_3 - match_w - m.space_2);
        const float filter_w = std::min(desired_filter, max_filter);

        // Filter pill styled like the global header search field.
        ui_push_regular(16.5f);
        const float text_pad_x = 32.0f * m.layout_scale;
        const float pad_y = std::max(1.0f, (field_h - ImGui::GetFontSize()) * 0.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(text_pad_x, pad_y));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, pill_r);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ui_c().frame_bg);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ui_c().frame_bg_hovered);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ui_c().frame_bg_active);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, ui_c().text_muted);
        ImGui::SetNextItemWidth(filter_w);
        ImGui::SetNextItemAllowOverlap();
        const bool filter_edited = ImGui::InputTextWithHint(
            "##downloads_filter", "Filter downloads\xE2\x80\xA6", s_downloads_filter,
            sizeof(s_downloads_filter));
        const ui_kbd::ItemResult filter_kb = ui_kbd::item(pill_r);
        const ImVec2 filter_pos = ImGui::GetItemRectMin();
        const ImVec2 filter_max = ImGui::GetItemRectMax();
        const bool filter_active = ImGui::IsItemActive();
        const bool filter_hovered = ImGui::IsItemHovered();
        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(2);
        ImGui::PopFont();

        if (filter_edited)
        {
            s_filter_applied = std::string(s_downloads_filter);
            ui_scroll_to_top();
            state.repaint_requested = true;
        }

        static float s_filter_glow = 0.0f;
        const float glow_target =
            filter_active ? 1.0f : ((filter_hovered || filter_kb.focused) ? 0.35f : 0.0f);
        s_filter_glow = ui_anim_approach(s_filter_glow, glow_target, 18.0f);
        if (std::fabs(s_filter_glow - glow_target) < 0.002f)
            s_filter_glow = glow_target;
        else
            ui_anim_request();

        ImDrawList *fdl = ImGui::GetWindowDrawList();
        if (s_filter_glow > 0.01f)
        {
            fdl->AddRect(ImVec2(filter_pos.x - 1.5f, filter_pos.y - 1.5f),
                         ImVec2(filter_max.x + 1.5f, filter_max.y + 1.5f),
                         ui_accent_u32(0.11f * s_filter_glow), pill_r + 1.5f, 0,
                         3.0f);
        }
        const ImVec4 base_border = ui_c().border;
        const ImVec4 accent_border = ui_c().accent;
        const float glow_t = std::clamp(s_filter_glow, 0.0f, 1.0f);
        const ImVec4 border_mix(
            base_border.x + (accent_border.x - base_border.x) * glow_t,
            base_border.y + (accent_border.y - base_border.y) * glow_t,
            base_border.z + (accent_border.z - base_border.z) * glow_t,
            base_border.w + (0.55f - base_border.w) * glow_t);
        fdl->AddRect(filter_pos, filter_max, ui_col(border_mix), pill_r, 0, 1.0f);
        ui_draw_icon(fdl, UiIcon::Search,
                     ImVec2(filter_pos.x + 17.0f * m.layout_scale,
                            (filter_pos.y + filter_max.y) * 0.5f),
                     14.5f * m.layout_scale,
                     s_filter_glow > 0.01f ? ui_accent_text_u32()
                                           : ui_text_muted_u32(),
                     1.5f);

        if (s_downloads_filter[0] != '\0')
        {
            const float cb_size = field_h * 0.78f;
            ImGui::SetCursorScreenPos(
                ImVec2(filter_max.x - cb_size - 4.0f * m.layout_scale,
                       filter_pos.y + (field_h - cb_size) * 0.5f));
            if (ui_icon_button("##downloads_filter_clear", UiIcon::Close, cb_size,
                               false, 0, "Clear filter"))
            {
                s_downloads_filter[0] = '\0';
                s_filter_applied.clear();
                ui_scroll_to_top();
                state.repaint_requested = true;
            }
        }

        if (!match_txt.empty())
        {
            const ImVec2 msz = g_ui_fonts.body->CalcTextSizeA(
                match_fs, FLT_MAX, 0.0f, match_txt.c_str());
            fdl->AddText(g_ui_fonts.body, match_fs,
                         ImVec2(filter_pos.x + filter_w + m.space_2,
                                row_origin.y + (field_h - msz.y) * 0.5f),
                         ui_with_alpha(ui_text_dim_u32(), 0.78f), match_txt.c_str());
        }

        // Sort pill: matching ghost pill with a right-aligned chevron.
        ImGui::SetCursorScreenPos(ImVec2(sort_x, row_origin.y));
        ImGui::PushID("downloads_sort_pill");
        const ImGuiID sort_uid = ImGui::GetID("##downloads_sort_click");
        ImGui::InvisibleButton("##downloads_sort_click", ImVec2(sort_w, field_h));
        const bool sort_hovered = ImGui::IsItemHovered();
        const bool sort_clicked = ImGui::IsItemClicked();
        const ui_kbd::ItemResult sort_kb = ui_kbd::item(pill_r);
        const bool sort_clicked_all = sort_clicked || sort_kb.activated;
        const bool sort_lit = sort_hovered || sort_kb.focused;
        const float sort_hv = ui_pill_hover_value(sort_uid, sort_lit);
        (void)ui_pill_pulse_value(sort_uid, ImGui::GetTime(), sort_clicked_all);
        if (sort_lit)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        ImDrawList *sdl = ImGui::GetWindowDrawList();
        const ImVec2 sort_pos(sort_x, row_origin.y);
        const ImVec2 sort_max(sort_x + sort_w, row_origin.y + field_h);
        const ImVec2 sort_centre((sort_pos.x + sort_max.x) * 0.5f,
                                 (sort_pos.y + sort_max.y) * 0.5f);
        sdl->AddRectFilled(sort_pos, sort_max,
                           ImGui::GetColorU32(ImVec4(1, 1, 1, 0.035f + 0.045f * sort_hv)),
                           pill_r);
        sdl->AddRect(sort_pos, sort_max,
                     ui_with_alpha(ui_border_u32(), 0.7f + 0.3f * sort_hv), pill_r,
                     0, 1.0f);
        const float sort_fs = 16.0f * m.text_scale;
        const ImVec2 label_sz = g_ui_fonts.medium->CalcTextSizeA(
            sort_fs, FLT_MAX, 0.0f, sort_label.c_str());
        const float pad_l = 15.0f * m.layout_scale;
        const float chev_sz = 13.0f * m.layout_scale;
        const ImU32 text_col = ui_with_alpha(
            sort_lit ? ui_text_u32() : ui_text_dim_u32(), 1.0f);
        const ImU32 chev_col = ui_with_alpha(
            sort_lit ? ui_accent_text_u32() : ui_text_muted_u32(), 1.0f);
        sdl->AddText(g_ui_fonts.medium, sort_fs,
                     ImVec2(sort_pos.x + pad_l, sort_centre.y - label_sz.y * 0.5f),
                     text_col, sort_label.c_str());
        ui_draw_icon(sdl, UiIcon::ChevronDown,
                     ImVec2(sort_max.x - pad_l - chev_sz * 0.5f, sort_centre.y),
                     chev_sz, chev_col, 1.7f);
        ImGui::PopID();

        if (sort_clicked_all)
            ImGui::OpenPopup("##downloads_sort_popup");

        const float bottom_safe =
            std::min(std::max(m.bottom_h, 80.0f * m.layout_scale),
                     ImGui::GetIO().DisplaySize.y * 0.28f) +
            8.0f * m.layout_scale;
        const float popup_y = row_origin.y + field_h + m.space_1;
        const float max_pop_h =
            std::max(100.0f * m.layout_scale,
                     ImGui::GetIO().DisplaySize.y - bottom_safe - popup_y);
        const bool light_popup = ui_theme_is_light();
        ImVec4 popup_surface = ui_c().surface;
        if (!light_popup)
        {
            popup_surface.x = std::min(1.0f, popup_surface.x + 0.018f);
            popup_surface.y = std::min(1.0f, popup_surface.y + 0.018f);
            popup_surface.z = std::min(1.0f, popup_surface.z + 0.022f);
        }
        popup_surface.w = 1.0f;
        const ImVec4 popup_border =
            light_popup ? ui_c().border : ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
        const float popup_rounding = m.radius_md;

        ImGui::SetNextWindowPos(ImVec2(sort_x, popup_y), ImGuiCond_Always);
        ImGui::SetNextWindowSizeConstraints(ImVec2(sort_w, 0.0f),
                                            ImVec2(sort_w, max_pop_h));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(m.space_3, m.space_2));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(0.0f, 2.0f * m.layout_scale));
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, popup_rounding);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * m.layout_scale);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ui_overlay_vec4(0.22f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ui_overlay_vec4(0.32f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ui_overlay_vec4(0.42f));
        if (ImGui::BeginPopup("##downloads_sort_popup", ImGuiWindowFlags_NoBackground))
        {
            ImDrawList *pdl = ImGui::GetWindowDrawList();
            pdl->ChannelsSplit(2);
            pdl->ChannelsSetCurrent(1);
            int chosen = -1;
            for (int i = 0; i < 5; ++i)
            {
                if (ui_menu_row(kSortItems[i], kSortIcons[i], false, false,
                                i == sort_mode))
                    chosen = i;
            }
            if (chosen >= 0 && chosen != sort_mode)
            {
                state.downloads_sort = chosen;
                ui_scroll_to_top();
                state.repaint_requested = true;
                ImGui::CloseCurrentPopup();
            }
            const ImVec2 pp = ImGui::GetWindowPos();
            const ImVec2 ps = ImGui::GetWindowSize();
            const ImVec2 pe(pp.x + ps.x, pp.y + ps.y);
            const float ls = m.layout_scale;
            pdl->ChannelsSetCurrent(0);
            pdl->PushClipRectFullScreen();
            for (int i = 4; i >= 1; --i)
            {
                const float grow = (float)i * 2.4f * ls;
                pdl->AddRectFilled(ImVec2(pp.x - grow, pp.y - grow + 3.0f * ls),
                                   ImVec2(pe.x + grow, pe.y + grow + 4.0f * ls),
                                   IM_COL32(0, 0, 0, (int)(255.0f * 0.050f)),
                                   popup_rounding + grow);
            }
            pdl->AddRectFilled(pp, pe, ui_col(popup_surface), popup_rounding);
            pdl->AddRect(pp, pe, ui_col(popup_border), popup_rounding, 0, 1.0f);
            pdl->PopClipRect();
            pdl->ChannelsMerge();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(5);

        ImGui::SetCursorScreenPos(ImVec2(row_origin.x, row_origin.y + field_h));
        ImGui::Dummy(ImVec2(avail, m.space_1));
    }

    std::vector<std::string> pending_deletes;
    ui_selection_bar(state, work, "downloads", true, true, -1, &pending_deletes);

    const bool fade_enabled = state.settings.edge_fade_height > 0.5f;
    const float fade_base =
        fade_enabled
            ? std::clamp(ql.row_h * 0.72f / std::max(0.001f, m.layout_scale),
                         32.0f, 40.0f)
            : 0.0f;
    const float fade_px = ui_px(fade_base);

    if (work.empty())
    {
        const bool filtered = !filter_lower.empty() || is_local_search_list(state);
        draw_downloads_empty_state(
            filtered ? "No downloads match your filter" : "No offline tracks yet",
            filtered ? "Try a different title, artist, or album, or clear the filter."
                     : "Right-click a track and choose Download to keep it offline.");
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
        ui_draw_scroll_edge_fades(fade_base);
        return;
    }

    draw_downloads_column_labels(avail, ql, m);

    const double reveal_start = ui_anim_track_list_reveal(
        "downloads", work, (uint64_t)(uintptr_t)&state.downloaded_tracks);
    const float start_y = ImGui::GetCursorPosY();
    auto kbd_list = ui_kbd::list_begin("downloads", count, ql.pitch, 1);
    ImGuiListClipper clipper;
    clipper.Begin(count, ql.pitch);
    ui_kbd::list_include(clipper);

    bool request_delete_popup = false;
    static std::string s_confirm_delete_id;
    static std::string s_confirm_delete_title;

    while (clipper.Step())
    {
        ImGui::SetCursorPosY(start_y + clipper.DisplayStart * ql.pitch);
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const Track &track = work[(size_t)i];
            const ImVec2 row_origin = ImGui::GetCursorScreenPos();
            const float row_x = row_origin.x;
            const float row_y = row_origin.y;

            float appear = 1.0f;
            if (ui_animations_enabled() && reveal_start > 0.0)
            {
                const float dur = std::max(0.001f, ui_anim_duration(0.22f));
                const int stag = std::max(0, i - clipper.DisplayStart);
                const float delay = ui_anim_delay(0.018f * (float)std::min(stag, 16));
                const float t = std::clamp(
                    (float)((ImGui::GetTime() - reveal_start - delay) / dur),
                    0.0f, 1.0f);
                appear = ui_anim_ease_out(t);
                if (t < 1.0f)
                    ui_anim_request();
            }
            const float slide = (1.0f - appear) * ui_anim_offset(ui_px(6.0f));
            const float draw_y = row_y + slide;

            const ImVec2 amin(row_x + ql.art_x,
                              draw_y + (ql.row_h - ql.art) * 0.5f);
            const ImVec2 amax(amin.x + ql.art, amin.y + ql.art);
            const float text_x = row_x + ql.text_x;
            const float more_x = row_x + ql.more_x;
            const float more_y = draw_y + (ql.row_h - ql.more_w) * 0.5f;
            const float action_y = draw_y + (ql.row_h - ql.action_btn) * 0.5f;
            const float actions_left_x = row_x + ql.actions_left;
            const float actions_right_x = actions_left_x + ql.actions_w;

            ui_kbd::SuspendItems suspend_items;
            ImGui::PushID(i);
            const ImVec2 row_min(row_x, draw_y);
            const ImVec2 row_max(row_x + ql.full_w, draw_y + ql.row_h);
            ui_kbd::hint_row(i, row_min, row_max);

            ImGui::SetCursorScreenPos(ImVec2(row_x, row_y));
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##download_row", ImVec2(ql.full_w, ql.row_h),
                                   ImGuiButtonFlags_MouseButtonLeft |
                                       ImGuiButtonFlags_MouseButtonRight);
            const ImGuiID row_id = ImGui::GetItemID();
            const bool row_hovered = ImGui::IsItemHovered();
            const bool row_left_raw = ImGui::IsItemClicked(ImGuiMouseButton_Left);
            const bool row_right_raw = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            const bool row_double_raw =
                ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

            ImGui::SetCursorScreenPos(ImVec2(more_x, more_y));
            ImGui::PushID(900);
            ImGui::InvisibleButton("##downloads_more", ImVec2(ql.more_w, ql.more_w));
            const bool more_hov = ImGui::IsItemHovered();
            const bool more_clicked = ImGui::IsItemClicked();
            ImGui::PopID();
            if (more_hov)
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("More");
            }

            const ImGuiIO &io = ImGui::GetIO();
            const ImVec2 mouse = io.MousePos;
            const bool window_hovered = ImGui::IsWindowHovered();
            const bool actions_area_hovered =
                window_hovered && mouse.x >= actions_left_x &&
                mouse.x <= actions_right_x && mouse.y >= action_y &&
                mouse.y <= action_y + ql.action_btn;
            const bool hovered = row_hovered || actions_area_hovered || more_hov;
            const bool keyboard_focused = ui_kbd::row_focused(i);
            const float hover_t =
                ui_pill_hover_value(row_id, hovered || keyboard_focused);
            const float vis_hover = hover_t * appear;

            if ((hovered || keyboard_focused) && !track.id.empty())
            {
                if (state.hovered_track_id != track.id)
                {
                    state.hovered_track_id = track.id;
                    state.hovered_track_since = ImGui::GetTime();
                }
                state.hovered_track_frame = ImGui::GetFrameCount();
            }
            else if (!hovered && !keyboard_focused &&
                     state.hovered_track_id == track.id)
            {
                state.hovered_track_id.clear();
            }

            bool action_created = false;
            bool action_hov[3] = {false, false, false};
            int action_clicked = -1;
            if (vis_hover > 0.005f || actions_area_hovered)
            {
                action_created = true;
                for (int a = 0; a < 3; ++a)
                {
                    ImGui::SetCursorScreenPos(
                        ImVec2(actions_left_x +
                                   (float)a * (ql.action_btn + ql.action_gap),
                               action_y));
                    ImGui::PushID(100 + a);
                    ImGui::InvisibleButton("##download_action",
                                           ImVec2(ql.action_btn, ql.action_btn));
                    action_hov[a] = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked())
                        action_clicked = a;
                    ImGui::PopID();
                    if (action_hov[a])
                    {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        if (a == 0)
                            ImGui::SetTooltip(is_track_liked(state, track.id)
                                                  ? "Unlike"
                                                  : "Like");
                        else if (a == 1)
                            ImGui::SetTooltip("Play next");
                        else
                            ImGui::SetTooltip("Add to queue");
                    }
                }
            }

            bool widget_click_captured = more_clicked || action_clicked >= 0;
            const bool art_clicked =
                row_left_raw && mouse.x >= amin.x && mouse.x <= amax.x &&
                mouse.y >= amin.y && mouse.y <= amax.y;
           const bool current = !state.current_track_id.empty() &&
                                 track.id == state.current_track_id;
            if (art_clicked && !widget_click_captured)
            {
                widget_click_captured = true;
                if (current)
                {
                    if (state.playing.load())
                        state.user_pause_requested = true;
                    else
                        state.user_play_requested = true;
                    state.repaint_requested = true;
                }
                else
                    ui_play_track(state, track, i);
            }

            if (action_clicked == 0)
                toggle_like(state, track);
            else if (action_clicked == 1)
            {
                if (queue_add_next(state, track))
                    ui_notify(UiNotifyType::Success, "Play next",
                              track.title.empty()
                                  ? "Added to the queue."
                                  : track.title + " will play next.",
                              3.0f);
                else
                    ui_notify(UiNotifyType::Info, "Already in queue",
                              track.title.empty()
                                  ? "This song is already in the queue."
                                  : track.title + " is already in the queue.",
                              3.0f);
            }
            else if (action_clicked == 2)
            {
                if (queue_add_end(state, track))
                    ui_notify(UiNotifyType::Success, "Added to queue",
                              track.title.empty()
                                  ? "Added to the queue."
                                  : track.title + " added to the queue.",
                              3.0f);
                else
                    ui_notify(UiNotifyType::Info, "Already in queue",
                              track.title.empty()
                                  ? "This song is already in the queue."
                                  : track.title + " is already in the queue.",
                              3.0f);
            }

            if (row_left_raw && !widget_click_captured)
                ui_kbd::row_clicked(i);

            const bool plain_click = row_left_raw && !widget_click_captured;
            if (plain_click)
            {
                const bool ctrl = io.KeyCtrl;
                const bool shift = io.KeyShift;
                if (ctrl)
                {
                    if (state.selected_track_ids.count(track.id))
                        state.selected_track_ids.erase(track.id);
                    else
                        state.selected_track_ids.insert(track.id);
                    state.selection_anchor = track.id;
                }
                else if (shift && !state.selection_anchor.empty())
                {
                    int anchor_idx = -1;
                    for (int j = 0; j < count; ++j)
                        if (work[(size_t)j].id == state.selection_anchor)
                        {
                            anchor_idx = j;
                            break;
                        }
                    if (anchor_idx >= 0)
                    {
                        const int lo = std::min(anchor_idx, i);
                        const int hi = std::max(anchor_idx, i);
                        for (int j = lo; j <= hi; ++j)
                            state.selected_track_ids.insert(work[(size_t)j].id);
                    }
                    else
                    {
                        state.selected_track_ids.insert(track.id);
                        state.selection_anchor = track.id;
                    }
                }
                else
                {
                    state.selected_track_ids.clear();
                    state.selection_anchor.clear();
                }
                if (state.settings.single_click_play && !ctrl && !shift &&
                    !art_clicked)
                    ui_play_track(state, track, i);
            }

            const bool row_activated = ui_kbd::row_activated(i);
            const bool touch_play =
                plain_click && ui_touch_tap_recent() && !art_clicked;
            const bool dbl_play = row_double_raw && hovered && !widget_click_captured &&
                                  !art_clicked && !state.settings.single_click_play;
            const bool kb_play = row_activated && !widget_click_captured;
            if (action_clicked < 0 && (touch_play || dbl_play || kb_play))
                ui_play_track(state, track, i);

            const ui_kbd::Action nav_action = ui_kbd::row_action(i);
            if (nav_action != ui_kbd::Action::None)
            {
                switch (nav_action)
                {
                case ui_kbd::Action::Like:
                    toggle_like(state, track);
                    break;
                case ui_kbd::Action::Queue:
                    queue_add_end(state, track);
                    break;
                case ui_kbd::Action::Delete:
                    s_confirm_delete_id = track.id;
                    s_confirm_delete_title = track.title;
                    request_delete_popup = true;
                    break;
                default:
                    break;
                }
            }

            const bool open_menu =
                more_clicked ||
                (row_right_raw && hovered && !actions_area_hovered && !more_hov) ||
                ui_kbd::row_menu_requested(i);
            if (open_menu)
                ImGui::OpenPopup("TrackContextMenu");

            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (keyboard_focused)
                ui_kbd::draw_ring(row_min, row_max, m.radius_sm);
            const bool selected = state.selected_track_ids.count(track.id) > 0;
            const bool visual_range = ui_kbd::row_in_visual_range(i);
            if (visual_range && !state.selection_context.empty() && !track.id.empty())
                state.selected_track_ids.insert(track.id);
            if (current)
                dl->AddRectFilled(row_min, row_max,
                                  ui_accent_u32((0.080f + 0.020f * vis_hover) * appear),
                                  m.radius_sm);
            else if (selected || visual_range)
                dl->AddRectFilled(row_min, row_max,
                                  ui_accent_u32(0.060f * appear), m.radius_sm);
            else if (vis_hover > 0.001f)
                dl->AddRectFilled(row_min, row_max,
                                  ui_accent_u32(0.070f * vis_hover * appear),
                                  m.radius_sm);

            // Index / active-track equalizer.
            if (current)
            {
                const bool playing = state.playing.load();
                const bool eq_anim = playing && ui_animations_enabled();
                const float eq_h = 12.0f * m.layout_scale;
                const float bar_w = std::max(2.0f * m.layout_scale,
                                             2.2f * m.layout_scale);
                const float bar_gap = 2.0f * m.layout_scale;
                const float total_w = bar_w * 3.0f + bar_gap * 2.0f;
                const float base_x = row_x + ql.index_x - total_w * 0.5f;
                const float base_y = draw_y + ql.row_h * 0.5f + eq_h * 0.5f;
                const float t_eq = eq_anim ? (float)ImGui::GetTime() : 0.0f;
                const float speeds[3] = {5.4f, 7.1f, 6.2f};
                const float phases[3] = {0.0f, 1.9f, 3.7f};
                for (int b = 0; b < 3; ++b)
                {
                    const float h01 = eq_anim
                                          ? 0.28f + 0.72f * (0.5f + 0.5f * std::sin(
                                                                 t_eq * speeds[b] + phases[b]))
                                          : 0.36f;
                    const float bh = eq_h * h01;
                    const float bx = base_x + (float)b * (bar_w + bar_gap);
                    dl->AddRectFilled(
                        ImVec2(bx, base_y - bh), ImVec2(bx + bar_w, base_y),
                        ui_with_alpha(ui_accent_u32(eq_anim ? 0.95f : 0.46f),
                                      appear),
                        bar_w * 0.5f);
                }
                if (eq_anim)
                    ui_anim_request();
            }
            else
            {
                const std::string idx = std::to_string(i + 1);
                const float idx_fs = 14.5f * m.text_scale;
                const ImVec2 isz = g_ui_fonts.medium->CalcTextSizeA(
                    idx_fs, FLT_MAX, 0.0f, idx.c_str());
                dl->AddText(g_ui_fonts.medium, idx_fs,
                            ImVec2(row_x + ql.index_x - isz.x * 0.5f,
                                   draw_y + (ql.row_h - isz.y) * 0.5f),
                            ui_with_alpha(ui_text_muted_u32(), appear * 0.92f),
                            idx.c_str());
            }

            std::string thumb = track.thumbnail_url;
            if (thumb.empty() && !track.id.empty() &&
                track.id.rfind("local:", 0) != 0)
                thumb = "https://img.youtube.com/vi/" + track.id + "/hqdefault.jpg";
            ui_draw_cover(dl, thumb, amin, amax, m.radius_sm, appear, UiIcon::Album,
                          "downloads_row", false, false);
            if (vis_hover > 0.001f)
            {
                dl->AddRectFilled(amin, amax,
                                  IM_COL32(0, 0, 0, (int)(112.0f * vis_hover)),
                                  m.radius_sm);
                const ImVec2 pc((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f);
                const float badge_r = ql.art * 0.28f;
                dl->AddCircleFilled(pc, badge_r,
                                    ui_accent_u32(0.95f * vis_hover), 24);
                const float icon_s = ql.art * 0.26f;
                const bool show_pause = current && state.playing.load();
                ui_draw_icon(dl, show_pause ? UiIcon::Pause : UiIcon::Play,
                             ImVec2(pc.x + (show_pause ? 0.0f : 1.0f * m.layout_scale),
                                    pc.y),
                             icon_s,
                             ui_with_alpha(ui_col(ui_c().on_accent), vis_hover),
                             std::clamp(icon_s * 0.096f, 1.3f, 2.0f));
            }

            std::string title_str =
                track.title.empty() ? "Unknown Title" : track.title;
            std::string artist_str =
                track.artist.empty() ? "Unknown Artist" : track.artist;
            if (track.is_video)
                artist_str = "Video  \xC2\xB7  " + artist_str;
            const bool unknown_artist = track.artist.empty() ||
                                        track.artist == "Unknown" ||
                                        track.artist == "Unknown Artist";
            const std::string title_draw = ui_ellipsize(
                g_ui_fonts.medium, ql.title_base, title_str, ql.text_w);
            const std::string artist_draw = ui_ellipsize(
                g_ui_fonts.body, ql.meta_base, artist_str, ql.text_w);
            const float title_fs = ql.title_base * m.text_scale;
            const float meta_fs = ql.meta_base * m.text_scale;
            const float block_h = ql.title_line + ql.inner_gap + ql.meta_line;
            const float ty = draw_y + (ql.row_h - block_h) * 0.5f;
            dl->PushClipRect(ImVec2(text_x - 2.0f, draw_y),
                             ImVec2(text_x + ql.text_w + 2.0f, draw_y + ql.row_h),
                             true);
            dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(text_x, ty),
                        ui_with_alpha(ui_text_u32(), appear), title_draw.c_str());
            dl->AddText(g_ui_fonts.body, meta_fs,
                        ImVec2(text_x, ty + ql.title_line + ql.inner_gap),
                        ui_with_alpha(unknown_artist ? ui_text_muted_u32()
                                                     : ui_text_dim_u32(),
                                      unknown_artist ? 0.86f * appear : appear),
                        artist_draw.c_str());
            dl->PopClipRect();

            const DownloadFileMeta &meta = meta_of(track);
            auto right_text = [&](const std::string &text, float right_x, ImU32 col,
                                  float fs) {
                if (text.empty())
                    return;
                const ImVec2 sz = g_ui_fonts.body->CalcTextSizeA(
                    fs, FLT_MAX, 0.0f, text.c_str());
                dl->AddText(g_ui_fonts.body, fs,
                            ImVec2(right_x - sz.x, draw_y + (ql.row_h - sz.y) * 0.5f),
                            col, text.c_str());
            };
            const float col_alpha =
                appear * (1.0f - std::clamp(vis_hover, 0.0f, 1.0f));
            if (col_alpha > 0.01f)
            {
                const int plays = play_count_for(state, track.id);
                if (plays > 0)
                    right_text(std::to_string(plays), row_x + ql.plays_right,
                               ui_with_alpha(ui_text_dim_u32(), col_alpha * 0.90f),
                               meta_fs);
                else
                    right_text("\xE2\x80\x94", row_x + ql.plays_right,
                               ui_with_alpha(ui_text_muted_u32(), col_alpha * 0.75f),
                               meta_fs);
                if (ql.show_size)
                {
                    if (meta.has_size)
                        right_text(downloads_fmt_size(meta.bytes),
                                   row_x + ql.size_right,
                                   ui_with_alpha(ui_text_dim_u32(), col_alpha * 0.95f),
                                   meta_fs);
                    else
                        right_text("\xE2\x80\x94", row_x + ql.size_right,
                                   ui_with_alpha(ui_text_muted_u32(),
                                                 col_alpha * 0.75f),
                                   meta_fs);
                }
            }
            if (track.duration_sec > 0)
                right_text(ui_format_duration(track.duration_sec),
                           row_x + ql.time_right,
                           ui_with_alpha(ui_text_dim_u32(), appear * 0.92f), meta_fs);

            if (meta.has_size && row_hovered && !actions_area_hovered && !more_hov)
            {
                const float sx0 = row_x + ql.size_x;
                const float sx1 = row_x + ql.size_right;
                if (mouse.x >= sx0 - 4.0f && mouse.x <= sx1 + 4.0f &&
                    mouse.y >= draw_y && mouse.y <= draw_y + ql.row_h)
                {
                    std::string tip = meta.format.empty() ? std::string("Audio")
                                                          : meta.format;
                    if (track.duration_sec > 0)
                    {
                        const double kbps =
                            (double)meta.bytes * 8.0 /
                            ((double)track.duration_sec * 1000.0);
                        const int k = (int)std::lround(kbps);
                        if (k > 0)
                            tip += "  \xC2\xB7  ~" + std::to_string(k) + " kbps";
                    }
                    ImGui::SetTooltip("%s", tip.c_str());
                }
            }

            const float qa = appear * std::clamp(vis_hover, 0.0f, 1.0f);
            if (action_created && qa > 0.001f)
            {
                const UiIcon icons[3] = {UiIcon::Heart, UiIcon::MoveTop,
                                         UiIcon::QueueAdd};
                const bool liked = is_track_liked(state, track.id);
                for (int a = 0; a < 3; ++a)
                {
                    const ImVec2 bmin(
                        actions_left_x +
                            (float)a * (ql.action_btn + ql.action_gap),
                        action_y);
                    const ImVec2 bmax(bmin.x + ql.action_btn,
                                      bmin.y + ql.action_btn);
                    const bool active = a == 0 && liked;
                    if (active)
                        dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.95f * qa),
                                          m.radius_sm);
                    else if (action_hov[a])
                        dl->AddRectFilled(bmin, bmax, ui_accent_u32(0.10f * qa),
                                          m.radius_sm);
                    const ImU32 col =
                        active
                            ? ui_with_alpha(ui_col(ui_c().on_accent), qa)
                            : ui_with_alpha(action_hov[a] ? ui_text_u32()
                                                          : ui_text_dim_u32(),
                                            qa);
                    const float icon_s = ql.action_btn * 0.52f;
                    ui_draw_icon(dl, icons[a],
                                 ImVec2((bmin.x + bmax.x) * 0.5f,
                                        (bmin.y + bmax.y) * 0.5f),
                                 icon_s, col,
                                 std::clamp(icon_s * 0.096f, 1.3f, 2.0f));
                }
            }

            if (more_hov)
                dl->AddRectFilled(ImVec2(more_x, more_y),
                                  ImVec2(more_x + ql.more_w, more_y + ql.more_w),
                                  ui_accent_u32(0.10f * appear), m.radius_sm);
            {
                const float icon_s = ql.more_w * 0.52f;
                ui_draw_icon(dl, UiIcon::More,
                             ImVec2(more_x + ql.more_w * 0.5f,
                                    more_y + ql.more_w * 0.5f),
                             icon_s,
                             ui_with_alpha(more_hov ? ui_text_u32()
                                                    : ui_text_muted_u32(),
                                           appear),
                             std::clamp(icon_s * 0.096f, 1.3f, 2.0f));
            }

            bool delete_requested = false;
            ui_track_context_menu(state, track, true, false, nullptr, nullptr,
                                  &delete_requested);
            if (delete_requested)
            {
                s_confirm_delete_id = track.id;
                s_confirm_delete_title = track.title;
                request_delete_popup = true;
            }
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(row_origin.x, row_y + ql.pitch));
        }
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_4 + fade_px));

    for (const std::string &id : pending_deletes)
    {
        delete_downloaded_track(state, id);
        state.selected_track_ids.erase(id);
        if (state.selection_anchor == id)
            state.selection_anchor.clear();
    }
    if (!pending_deletes.empty())
        state.repaint_requested = true;

    if (request_delete_popup)
        ImGui::OpenPopup("Delete offline copy?###downloads_delete");
    ImGui::SetNextWindowSizeConstraints(ImVec2(340.0f * m.layout_scale, 0.0f),
                                        ImVec2(500.0f * m.layout_scale, FLT_MAX));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(m.space_4, m.space_4));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ui_popup_bg());
    ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
    if (ImGui::BeginPopupModal("Delete offline copy?###downloads_delete", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize))
    {
        ui_push_medium(20.0f);
        ImGui::TextUnformatted("Delete offline copy?");
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, m.space_2));
        const std::string msg =
            (s_confirm_delete_title.empty()
                 ? std::string("This track")
                 : "\"" + s_confirm_delete_title + "\"") +
            " will be removed from disk. You can download it again later.";
        ui_push_small();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 360.0f * m.layout_scale);
        ImGui::TextColored(ui_c().text_muted, "%s", msg.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, m.space_4));

        const float bh = 32.0f * m.layout_scale;
        const float w_cancel = downloads_pill_width("Cancel", bh, m);
        const float w_remove = downloads_pill_width("Remove offline copy", bh, m);
        const ImVec2 bp = ImGui::GetCursorScreenPos();
        const float modal_avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const float bx =
            bp.x + std::max(0.0f, modal_avail - w_cancel - m.space_2 - w_remove);
        bool do_remove = false;
        bool do_cancel = false;
        if (ui_pill_button("downloads_delete_cancel", "Cancel", UiIcon::Close,
                           ImVec2(bx, bp.y), ImVec2(w_cancel, bh), false, 1.0f,
                           true))
            do_cancel = true;
        if (ui_pill_button("downloads_delete_confirm", "Remove offline copy",
                           UiIcon::Close,
                           ImVec2(bx + w_cancel + m.space_2, bp.y),
                           ImVec2(w_remove, bh), true, 1.0f, true))
            do_remove = true;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape))
            do_cancel = true;
        if (do_remove)
        {
            const std::string id = s_confirm_delete_id;
            const std::string title = s_confirm_delete_title;
            if (!id.empty())
            {
                delete_downloaded_track(state, id);
                state.selected_track_ids.erase(id);
                if (state.selection_anchor == id)
                    state.selection_anchor.clear();
                ui_notify(UiNotifyType::Success, "Offline copy removed",
                          title.empty() ? "The cached file was deleted."
                                        : title + " was removed from disk.",
                          4.0f);
                state.repaint_requested = true;
            }
            s_confirm_delete_id.clear();
            s_confirm_delete_title.clear();
            ImGui::CloseCurrentPopup();
        }
        else if (do_cancel)
        {
            s_confirm_delete_id.clear();
            s_confirm_delete_title.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    ui_draw_scroll_edge_fades(fade_base);
}

static void draw_list_page(AppState &state, const AppLayout &layout, float width)
{
    const UiMetrics &m = ui_m();
    std::string page_key = "list_page_" + std::to_string((int)state.current_tab);
    if (state.local_search_active &&
        (state.current_tab == Tab::Downloads || state.current_tab == Tab::Liked))
        page_key += "_search";
    ImGui::PushID(page_key.c_str());
    ImGui::SetCursorPos(ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.content_pad, m.space_3));
    ImGui::BeginChild("ListPage", ImVec2(width, layout.body_size.y),
                      ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    smooth_scroll_child();

    // A new query replaces the rows without changing this child's ID, so
    // ImGui would keep the previous scroll offset and leave the user looking
    // at row 40 of a freshly built list. Jump back to the top on any query
    // change (including clearing it). Tab switches are left alone: each list
    // page keeps its own scroll state.
    static Tab s_scroll_query_tab = Tab::Home;
    static std::string s_scroll_query;
    {
        const std::string list_query(state.search_buffer);
        const bool same_tab = state.current_tab == s_scroll_query_tab;
        if (same_tab && list_query != s_scroll_query &&
            (list_query[0] != '\0' || s_scroll_query[0] != '\0') &&
            !ui_nav_scroll_restored_this_frame())
            ui_scroll_to_top();
        s_scroll_query_tab = state.current_tab;
        s_scroll_query = list_query;
    }

    ui_scroll_top_begin();

    const bool hero_title_present =
        (state.current_tab == Tab::Liked || state.current_tab == Tab::History) &&
        !is_local_search_list(state);
    if (!hero_title_present)
    {
        std::string htitle, hsub;
        if (page_heading_for_state(state, htitle, hsub))
            ui_draw_page_heading(htitle.c_str(), hsub.empty() ? nullptr : hsub.c_str());
    }

    if (state.current_tab == Tab::Downloads)
    {
        draw_downloads_page(state);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopID();
        return;
    }

    TrackListPtr tracks = source_for_tab(state);
    std::vector<std::string> pending_deletes;
    if (is_local_search_list(state))
        tracks = alias_of(state.local_search_results);

    const bool history = state.current_tab == Tab::History;
    const bool downloads = state.current_tab == Tab::Downloads;
    const bool liked = state.current_tab == Tab::Liked;
    const bool home = state.current_tab == Tab::Home;
    const bool hero_tab = (history || downloads || liked) && !is_local_search_list(state);

    // Motion clock: replays the hero entrance whenever the tab reappears.
    const double hero_now = ImGui::GetTime();
    static uint64_t s_list_last_epoch = (uint64_t)-1;
    static double s_list_start = 0.0;
    if (s_list_last_epoch != ui_page_epoch())
        s_list_start = hero_now;
    s_list_last_epoch = ui_page_epoch();
    if (s_list_start <= 0.0)
        s_list_start = hero_now;
    ListPageAnim anim;
    anim.now = hero_now;
    anim.start = s_list_start;
    if (hero_tab && ui_animations_enabled() &&
        (float)(anim.now - anim.start) < ui_anim_delay(1.0f) + ui_anim_duration(0.9f))
        ui_anim_request();

    // Sorted views (Liked/Downloads with a sort mode) are cached: copying
    // and sorting a few thousand rows per frame (with per-comparison string
    // allocations) dominated animation frames. Recompute only when the
    // source list, sort mode, or play counts (used by "Most played") change.
    static std::vector<Track> s_sorted;
    static std::vector<Track> s_sorted_src;
    static int s_sorted_mode = -1;
    static Tab s_sorted_tab = Tab::Home;
    static size_t s_sorted_counts = 0;
    if (tracks && (liked || downloads))
    {
        int &sort_mode = downloads ? state.downloads_sort : state.liked_sort;
        if (sort_mode > 0 && sort_mode <= 4)
        {
            const bool stale = (s_sorted_src.empty() && !tracks->empty()) ||
                               s_sorted_mode != sort_mode || s_sorted_tab != state.current_tab ||
                               s_sorted_counts != state.play_counts.size() ||
                               s_sorted_src.size() != tracks->size() ||
                               (!s_sorted_src.empty() && !tracks->empty() &&
                                (s_sorted_src.front().id != tracks->front().id ||
                                 s_sorted_src.back().id != tracks->back().id));
            if (stale)
            {
                s_sorted = *tracks;
                sort_tracks_for_view(s_sorted, sort_mode, state);
                s_sorted_src = *tracks;
                s_sorted_mode = sort_mode;
                s_sorted_tab = state.current_tab;
                s_sorted_counts = state.play_counts.size();
            }
            tracks = alias_of(s_sorted);
        }
    }
    const char *section = "Tracks";
    std::string meta;

    const bool home_search = home && state.search_buffer[0] != '\0';

    // The Home search field belongs to guests: with an account the feed itself
    // is the page, and the header field is right above it. Guests have no feed
    // to greet them, so the field becomes the content. It stays mounted while
    // a search is active -- otherwise the first keystroke would unmount the
    // focused input and focus would be lost after one letter.
    if (home && backend_is_guest())
    {
        if (home_search)
        {
            ui_home_search_field(state);
            ImGui::Dummy(ImVec2(0.0f, m.space_3));
        }
        else if (!tracks || tracks->empty())
        {
            draw_guest_home_landing(state);
            ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopID();
            return;
        }
    }

    auto album_results = std::atomic_load(&state.search_album_results);
    auto artist_results = std::atomic_load(&state.search_artist_results);
    int playlist_result_count = 0;
    if (home_search && state.search_filter == 3)
    {
        const std::string query = lower_copy(std::string(state.search_buffer));
        for (const auto &pl : state.playlists)
            if (lower_copy(pl.name).find(query) != std::string::npos)
                ++playlist_result_count;
    }

    if (home_search)
    {
        switch (state.search_filter)
        {
        case 1: section = "Album Results"; break;
        case 2: section = "Artist Results"; break;
        case 3: section = "Playlist Results"; break;
        default: section = "Search Results"; break;
        }
    }
    else if (home)
        section = "Made for You";
    else if (downloads)
        section = "Downloaded Songs";
    else if (state.current_tab == Tab::Radio)
        section = "Radio Station";
    else if (state.current_tab == Tab::Liked)
        section = "Liked Songs";
    else if (history)
        section = "Recently Played";

    int count = tracks ? (int)tracks->size() : 0;
    if (home_search && state.search_filter == 1)
        count = album_results ? (int)album_results->size() : 0;
    else if (home_search && state.search_filter == 2)
        count = artist_results ? (int)artist_results->size() : 0;
    else if (home_search && state.search_filter == 3)
        count = playlist_result_count;

    // NB: emptiness, not nullity -- dispatch_search clears the published
    // vector between searches, leaving a valid shared_ptr to an empty list.
    const bool searching = home_search && state.search_loading &&
                           state.search_filter == 0 && (!tracks || tracks->empty());
    if (is_local_search_list(state))
        section = "Search Results";
    const char *unit = state.search_filter == 1 ? "album" : state.search_filter == 2 ? "artist"
                       : state.search_filter == 3 ? "playlist" : "track";
    meta = searching ? "Searching..." : std::to_string(count) + " " + unit + (count == 1 ? "" : "s");

    // Recent searches sit above the recommendation feed, not between its
    // header and the tracks it describes.
    if (home && !home_search)
        draw_recent_searches(state);

    bool clear_history = false;
    static const std::vector<Track> k_empty_tracks;
    // Search owns a hero band too: "Top result" stays pinned above the chips
    // on every search tab so switching Songs/Albums/Artists doesn't shift the
    // page underneath the user.
    const bool search_top_visible =
        home_search && std::atomic_load(&state.search_top) != nullptr;
    if (search_top_visible)
    {
        draw_search_hero(state, tracks ? *tracks : k_empty_tracks, count, anim);
    }
    else if (hero_tab)
    {
        // The hero band carries title, counts and actions; no plain header.
        clear_history = draw_list_hero(state, tracks ? *tracks : k_empty_tracks,
                                       liked, downloads, history, anim);
    }
    else if (history && count > 0)
        clear_history = ui_section_header(section, meta.c_str(), "Clear history");
    else
        ui_section_header(section, meta.c_str(), nullptr);

    if (clear_history)
    {
        state.playback_history.clear();
        state.history_view = std::make_shared<const std::vector<Track>>();
        save_playback_history(state.playback_history);
        ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopID();
        return;
    }

    if (home_search)
    {
        draw_search_chips(state);
        if (state.search_filter != 0)
        {
            if (state.search_filter == 1)
                draw_search_album_grid(state);
            else if (state.search_filter == 2)
                draw_search_artist_grid(state);
            else
                draw_search_playlist_grid(state);
            ImGui::Dummy(ImVec2(0.0f, m.space_4));
            ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopID();
            return;
        }
    }

    // Backend errors surface as toast popups (bottom-right), not inline text.

    if (tracks == nullptr || tracks->empty())
    {
        bool home_failed;
        std::string home_error;
        bool search_failed;
        std::string search_error;
        {
            std::lock_guard<std::mutex> lock(state.fetch_error_mutex);
            home_failed = state.home_failed;
            home_error = state.home_error_msg;
            search_failed = state.search_failed;
            search_error = state.search_error_msg;
        }
        const BackendError backend_status = state.backend_status_snapshot();
        const bool show_guest = home && !searching && backend_is_guest();
        const bool show_auth = home && !searching && home_failed &&
                               backend_status.kind == BackendErrKind::Auth;
        if (hero_tab)
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim.stagger(0.12f, 0.5f));
        if (show_guest || show_auth)
        {
            const char *title = show_guest
                                    ? "Sign in to YouTube Music"
                                    : "Your YouTube Music session expired";
            const char *sub =
                show_guest
                    ? "Sign in for personalized recommendations. Search works "
                      "without an account."
                    : home_error.c_str();
            const int action =
                ui_sign_in_state(title, sub, show_guest ? "Search music" : nullptr);
            if (action == 1)
            {
                state.settings_focus_auth = true;
                ui_activate_tab(state, Tab::Settings);
                state.repaint_requested = true;
            }
            else if (action == 2)
            {
                // Stay on Home and focus the top search bar.
                state.focus_search_requested = true;
                state.repaint_requested = true;
            }
        }
        else if (home && home_failed && !searching)
        {
            // The home feed fetch failed with nothing on screen: say why and
            // offer a retry instead of an empty "Nothing here".
            if (ui_error_state(home_error.empty()
                                   ? "Couldn't load your recommendations."
                                   : home_error.c_str()))
            {
                {
                    std::lock_guard<std::mutex> lock(state.fetch_error_mutex);
                    state.home_failed = false;
                }
                state.home_refreshing = true;
                state.refresh_requested = true;
                state.repaint_requested = true;
            }
        }
        else if (home_search && search_failed && !state.search_loading)
        {
            if (ui_error_state(search_error.empty()
                                   ? "Couldn't search right now."
                                   : search_error.c_str()))
            {
                {
                    std::lock_guard<std::mutex> lock(state.fetch_error_mutex);
                    state.search_failed = false;
                }
                state.search_dirty = true;
                state.queued_search = state.search_buffer;
                state.queued_search_prefetch = false;
                state.search_loading = true;
                state.repaint_requested = true;
            }
        }
        else if (searching)
            ui_searching_state(UiIcon::Search, "Searching YouTube Music", "Looking for tracks");
        else if (home && state.search_buffer[0])
            ui_empty_state(UiIcon::Search, "No results", "Try a different search");
        else if (home && state.home_refreshing.load())
            ui_empty_state(UiIcon::Equalizer, "Refreshing your feed",
                           "Fetching from YouTube Music");
        else if (state.loading && home)
            ui_empty_state(UiIcon::Equalizer, "Loading your music", "Finding something good for you");
        else if (is_local_search_list(state))
            ui_empty_state(UiIcon::Search, "No matches", "Try a different search");
        else if (downloads)
            ui_empty_state(UiIcon::Download, "No downloads yet", "Right-click a track to keep it offline");
        else if (state.current_tab == Tab::Liked)
            ui_empty_state(UiIcon::Heart, "Nothing liked yet", "Tap the heart on a track you love");
        else if (state.current_tab == Tab::History)
            ui_empty_state(UiIcon::History, "No listening history", "Your recently played tracks will appear here");
        else if (state.current_tab == Tab::Radio)
            ui_empty_state(UiIcon::Radio, "Radio is quiet", "Start radio from any track");
        else
            ui_empty_state(UiIcon::Album, "Nothing here",
                           "Press / to search, P to start a party, or ? for shortcuts.");
        if (hero_tab)
            ImGui::PopStyleVar();
        ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopID();
        return;
    }

    if (liked || downloads)
    {
        int &sort_mode = downloads ? state.downloads_sort : state.liked_sort;
        static const char *sort_items[] = {"Default", "Title", "Artist", "Duration", "Most played"};
        // Cards land right behind the hero; the list below is held back by
        // list_entry_delay so the entrance reads hero -> cards -> songs.
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, hero_tab ? ll_clamp01f(anim.stagger(0.22f, 0.36f)) : 1.0f);
        // Sort selector as home-style pill chips instead of a combo box.
        const float chip_gap = m.space_1;
        for (int i = 0; i < 5; ++i)
        {
            if (i > 0)
                ImGui::SameLine(0.0f, chip_gap);
            ImGui::PushID(7000 + i);
            if (search_chip(sort_items[i], sort_mode == i))
                sort_mode = i;
            ImGui::PopID();
        }
        ImGui::Dummy(ImVec2(0.0f, m.space_1));
        ImGui::PopStyleVar();
    }

    std::string selection_context;
    if (liked)
        selection_context = "liked";
    else if (downloads)
        selection_context = "downloads";
    if (!selection_context.empty() && state.selection_context != selection_context)
    {
        state.selected_track_ids.clear();
        state.selection_anchor.clear();
        state.selection_context = selection_context;
    }

    if (!selection_context.empty())
        ui_selection_bar(state, *tracks, selection_context.c_str(), true, downloads, -1,
                         &pending_deletes);

    const float art = ui_elem("list_thumb", 48.0f);
    const float title_line = 24.0f * m.text_scale * 1.22f;
    const float meta_line = 18.0f * m.text_scale * 1.24f;
    const float row_h = std::max(art, title_line + m.space_1 + meta_line) +
                        m.row_pad_y * 2.0f * ui_elem("list_row", 1.0f);
    const float pitch = row_h + m.row_gap;

    std::string reveal_key;
    if (is_local_search_list(state))
    {
        reveal_key = "local_search_";
        reveal_key += std::to_string((int)state.current_tab);
    }
    else if (home)
        reveal_key = state.search_buffer[0] ? "home_search" : "home";
    else
        reveal_key = std::to_string((int)state.current_tab);

    // Home endless scroll: only the newly appended rows should animate; the
    // existing rows keep their (already finished) reveal so the page does
    // not flash/replay on every append.
    static int s_home_prev_count = 0;
    static double s_home_append_start = -1.0;
    static int s_home_append_base = 0;
    static bool s_home_append_active = false;
    static bool s_home_ever_appended = false;
    static int s_home_last_frame = -1;
    const bool is_home_list = home && state.search_buffer[0] == '\0';
    const bool is_search_list = home && state.search_buffer[0] != '\0';
    const int cur_count = tracks ? (int)tracks->size() : 0;
    if (is_home_list)
    {
        // Home was not drawn for a few frames (tab switch, search, lyrics-only):
        // start clean so the full list reveal plays again and the next batch of
        // recommendations is detected from the current count.
        const int frame = ImGui::GetFrameCount();
        if (s_home_last_frame < 0 || frame - s_home_last_frame > 2)
        {
            s_home_prev_count = cur_count;
            s_home_append_start = -1.0;
            s_home_append_base = 0;
            s_home_append_active = false;
            s_home_ever_appended = false;
        }
        s_home_last_frame = frame;

        if (cur_count > s_home_prev_count && s_home_prev_count > 0)
        {
            s_home_append_base = s_home_prev_count;
            s_home_append_start = ImGui::GetTime();
            s_home_append_active = true;
            s_home_ever_appended = true;
        }
        if (s_home_append_active && (ImGui::GetTime() - s_home_append_start > 1.0))
            s_home_append_active = false;
        if (cur_count < s_home_prev_count)
        {
            s_home_ever_appended = false;
            s_home_append_active = false;
        }
        s_home_prev_count = cur_count;
    }

    // Search refines in two stages: local matches appear immediately, then
    // online results are merged in behind them. Only rows that were not
    // already visible should animate; replaying the whole list on every
    // refinement makes the page flash.
    static std::string s_search_query;
    static std::unordered_set<std::string> s_search_seen;
    static std::unordered_set<std::string> s_search_append_ids;
    static double s_search_append_start = -1.0;
    static double s_search_reveal_start = -1.0;
    static uint64_t s_search_epoch = (uint64_t)-1;
    int search_append_first = -1;
    if (is_search_list && tracks)
    {
        const std::string query(state.search_buffer);
        const uint64_t epoch = ui_page_epoch();
        // Reset on a new query or a page change (tab switch / search cleared).
        // Do NOT reset on a frame gap: the app skips idle frames while the
        // backend is still searching, and treating that as a new page replays
        // the whole list when the online results arrive.
        if (s_search_epoch == (uint64_t)-1 || query != s_search_query ||
            epoch != s_search_epoch)
        {
            s_search_seen.clear();
            s_search_append_ids.clear();
            s_search_append_start = -1.0;
            s_search_reveal_start = -1.0;
            s_search_query = query;
            s_search_epoch = epoch;
        }
        if (!tracks->empty() && s_search_reveal_start < 0.0)
            s_search_reveal_start = ImGui::GetTime();

        bool has_new = false;
        for (const auto &t : *tracks)
            if (!s_search_seen.count(t.id))
                has_new = true;

        // Growth within the same query is a refinement; animate only the new
        // ids. The first batch for a query still uses the regular list reveal.
        if (has_new && !s_search_seen.empty())
        {
            s_search_append_ids.clear();
            for (const auto &t : *tracks)
                if (!s_search_seen.count(t.id))
                    s_search_append_ids.insert(t.id);
            s_search_append_start = ImGui::GetTime();
        }
        if (s_search_append_start > 0.0 &&
            ImGui::GetTime() - s_search_append_start > 1.0)
        {
            s_search_append_ids.clear();
            s_search_append_start = -1.0;
        }
        if (!s_search_append_ids.empty())
        {
            for (int i = 0; i < (int)tracks->size(); ++i)
                if (s_search_append_ids.count((*tracks)[i].id))
                {
                    search_append_first = i;
                    break;
                }
        }

        s_search_seen.clear();
        for (const auto &t : *tracks)
            s_search_seen.insert(t.id);
    }

    double base_reveal = -1.0;
    if (tracks)
    {
        const bool home_refining =
            is_home_list && (s_home_append_active || s_home_ever_appended);
        const bool search_refining = is_search_list && !s_search_append_ids.empty();
        if (home_refining || search_refining)
        {
            base_reveal = -1.0; // existing rows: no replay after an append
        }
        else if (is_search_list)
        {
            // Search has its own reveal clock: the initial batch (local or
            // remote) animates once, later refinements only animate new rows.
            base_reveal = s_search_reveal_start;
        }
        else
        {
            base_reveal = ui_anim_track_list_reveal(
                reveal_key.c_str(), *tracks, (uint64_t)(uintptr_t)tracks.get());
        }
    }

    std::string pending_delete_id;
    // Liked/Downloads put sort cards between the hero and the list. Delay the
    // first rows until the cards have settled (hero -> cards -> songs) instead
    // of letting the list race ahead of them.
    const double list_entry_delay = (liked || downloads) ? 0.46 : 0.0;
    const float start_y = ImGui::GetCursorPosY();
    std::string kbd_list_id = "tracks_";
    kbd_list_id += std::to_string((int)state.current_tab);
    if (is_local_search_list(state))
        kbd_list_id += "_search";
    auto kbd_list = ui_kbd::list_begin(kbd_list_id.c_str(), count, pitch, 1);
    ImGuiListClipper clipper;
    clipper.Begin(count, pitch);
    ui_kbd::list_include(clipper);
    while (clipper.Step())
    {
        ImGui::SetCursorPosY(start_y + clipper.DisplayStart * pitch);
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const Track &track = (*tracks)[i];
            TrackRowOptions opt;
            opt.show_rank = true;
            opt.rank = i + 1;
            opt.show_duration = true;
            opt.show_plays = home || liked || history || downloads;
            opt.show_delete = downloads;
            opt.art_size = art;
            double row_reveal = base_reveal;
            const bool appended_row =
                is_home_list && s_home_ever_appended && i >= s_home_append_base;
            const bool search_appended =
                is_search_list && s_search_append_ids.count(track.id) > 0;
            if (appended_row && s_home_append_active &&
                (ImGui::GetTime() - s_home_append_start < 1.0))
                row_reveal = s_home_append_start;
            else if (search_appended)
                row_reveal = s_search_append_start;
            opt.reveal_start =
                row_reveal > 0.0 ? row_reveal + list_entry_delay : row_reveal;
            // Stagger from the first row currently on screen (or from the start
            // of the appended batch) instead of the absolute list position:
            // a scrolled viewport would otherwise clamp every visible row to
            // the same delay and make the whole page animate as one block.
            const int reveal_base =
                search_appended
                    ? std::max(0, search_append_first)
                    : (appended_row ? s_home_append_base : clipper.DisplayStart);
            opt.reveal_index = std::max(0, i - reveal_base);
            opt.stagger_scroll_reveal = is_home_list || search_appended;
            opt.selected = !selection_context.empty() && state.selected_track_ids.count(track.id) > 0;
            TrackRowResult row = ui_track_row(state, track, i, opt);
            if (row.deleted)
            {
                pending_delete_id = row.deleted_id;
                state.selected_track_ids.erase(row.deleted_id);
                if (state.selection_anchor == row.deleted_id)
                    state.selection_anchor.clear();
            }
            if (!selection_context.empty() && row.clicked)
            {
                if (row.shift_clicked && !state.selection_anchor.empty())
                {
                    int anchor_idx = -1;
                    for (int j = 0; j < count; ++j)
                    {
                        if ((*tracks)[j].id == state.selection_anchor)
                        {
                            anchor_idx = j;
                            break;
                        }
                    }
                    if (anchor_idx >= 0)
                    {
                        const int lo = std::min(anchor_idx, i);
                        const int hi = std::max(anchor_idx, i);
                        for (int j = lo; j <= hi; ++j)
                            state.selected_track_ids.insert((*tracks)[j].id);
                    }
                    else
                    {
                        state.selected_track_ids.insert(track.id);
                        state.selection_anchor = track.id;
                    }
                }
                else if (row.ctrl_clicked)
                {
                    if (state.selected_track_ids.count(track.id))
                        state.selected_track_ids.erase(track.id);
                    else
                        state.selected_track_ids.insert(track.id);
                    state.selection_anchor = track.id;
                }
                else
                {
                    state.selected_track_ids.clear();
                    state.selection_anchor.clear();
                }
            }
        }
    }
    // Apply a deferred download deletion outside the row loop: erasing while
    // the clipper still holds indices would invalidate the remaining rows.
    if (!pending_delete_id.empty())
        pending_deletes.push_back(pending_delete_id);
    for (const std::string &id : pending_deletes)
        delete_downloaded_track(state, id);

    // Home endless scroll: fetch the next batch when the user nears the
    // bottom of the home list.
    if (state.current_tab == Tab::Home)
    {
        float scroll_y = ImGui::GetScrollY();
        float scroll_max = ImGui::GetScrollMaxY();
        if (state.search_buffer[0] == '\0' && state.home_has_more.load() && !state.home_loading_more.load() &&
            scroll_max > 0.0f && scroll_y >= scroll_max - (pitch * 30.0f))
        {
            state.home_loading_more = true;
            tasks::spawn([&state]() {
                bool has_more = false;
                auto more = fetch_recommendations_more(has_more);
                // Home continuations end after a few pages. Seed an endless
                // radio mix from the newest row so scrolling never dead-ends.
                if (more.empty())
                {
                    auto cur = std::atomic_load(&state.recommendations);
                    if (cur && !cur->empty())
                    {
                        more = fetch_radio(cur->back().id);
                        if (!more.empty())
                            has_more = true;
                    }
                }
                prefetch_urls_for(more, 10);
                auto cur = std::atomic_load(&state.recommendations);
                std::vector<Track> merged = cur ? *cur : std::vector<Track>{};
                std::unordered_set<std::string> seen;
                for (auto &t : merged)
                    seen.insert(t.id);
                int added = 0;
                for (auto &t : more)
                {
                    if (seen.count(t.id))
                        continue;
                    seen.insert(t.id);
                    merged.push_back(t);
                    ++added;
                }
                if (added > 0)
                {
                    std::atomic_store(&state.recommendations,
                                     std::make_shared<const std::vector<Track>>(std::move(merged)));
                    state.home_has_more = true;
                }
                else
                {
                    state.home_has_more = false;
                }
                state.home_loading_more = false;
                state.repaint_requested = true;
            });
        }
    }

    if (home && state.search_buffer[0] == '\0' && state.home_loading_more.load())
    {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float scale = m.layout_scale;
        const double now = ImGui::GetTime();
        const float anim = ui_animations_enabled() ? 1.0f : 0.0f;

        ImGui::PushStyleColor(ImGuiCol_Text, ui_c().text_dim);
        const std::string label = "Loading more tracks";
        float label_w = ImGui::CalcTextSize(label.c_str()).x;
        ImGui::SetCursorPosX((avail - label_w) * 0.5f);
        ImGui::TextUnformatted(label.c_str());
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.0f, m.space_2));

        ImDrawList *dl = ImGui::GetWindowDrawList();
        const float row_pad_x = m.row_pad_x;
        const float art = 48.0f * scale;
        const float more_w = 32.0f * scale;
        const float dur_w = 58.0f * scale;
        const float actions_w = more_w + m.space_2;
        const float hit_w = std::max(1.0f, avail - actions_w);
        const float text_x_off = row_pad_x + art + m.space_3;
        const float text_w = std::max(1.0f, hit_w - text_x_off - dur_w - m.space_2);
        const float title_line = 24.0f * m.text_scale * 1.22f;
        const float meta_line = 18.0f * m.text_scale * 1.24f;
        const float row_h = std::max(art, title_line + m.space_1 + meta_line) + m.row_pad_y * 2.0f;
        const float gap = m.row_gap;
        const int rows = 4;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        for (int i = 0; i < rows; ++i)
        {
            const float y = origin.y + (float)i * (row_h + gap);
            const float ax = origin.x + row_pad_x;
            const float ay = y + (row_h - art) * 0.5f;
            const float tx = origin.x + text_x_off;
            const float title_y = y + (row_h - (title_line + m.space_1 + meta_line)) * 0.5f;
            const float th = title_line;
            const float mh = meta_line * 0.85f;
            const float breath = 0.5f + 0.5f * sinf((float)now * 1.8f + (float)i * 0.7f);
            const float base_a = anim > 0.0f ? 0.030f + 0.024f * breath : 0.045f;

            // art square
            dl->AddRectFilled(ImVec2(ax, ay), ImVec2(ax + art, ay + art),
                              ui_overlay_u32(base_a), m.radius_sm);

            // title line
            dl->AddRectFilled(ImVec2(tx, title_y), ImVec2(tx + text_w, title_y + th * 0.72f),
                              ui_overlay_u32(base_a), th * 0.36f);
            // meta line
            dl->AddRectFilled(ImVec2(tx, title_y + title_line + m.space_1),
                              ImVec2(tx + text_w * 0.62f, title_y + title_line + m.space_1 + mh * 0.72f),
                              ui_overlay_u32(base_a * 0.8f), mh * 0.36f);

            // duration block on right
            const float dur_x = origin.x + hit_w - dur_w - m.space_2;
            const float dur_y = title_y + (title_line - 12.0f * m.text_scale) * 0.5f;
            dl->AddRectFilled(ImVec2(dur_x, dur_y),
                              ImVec2(dur_x + dur_w * 0.7f, dur_y + 12.0f * m.text_scale),
                              ui_overlay_u32(base_a * 0.6f), 3.0f * scale);

            // shimmer across art + title
            const float phase = fmodf((float)now * 0.42f + (float)i * 0.17f, 1.55f) - 0.25f;
            if (anim > 0.0f && phase > 0.0f && phase < 1.0f)
            {
                // art shimmer
                {
                    const float band = art * 0.18f;
                    const float centre = ax + art * phase;
                    const float x0 = std::max(ax, centre - band);
                    const float x1 = std::min(ax + art, centre + band);
                    if (x1 > x0)
                    {
                        const float a = 0.10f + 0.12f * (1.0f - fabsf(phase - 0.5f) * 2.0f);
                        dl->AddRectFilled(ImVec2(x0, ay), ImVec2(x1, ay + art),
                                          ui_accent_u32(a), m.radius_sm);
                    }
                }
                // title shimmer
                {
                    const float band = text_w * 0.18f;
                    const float centre = tx + text_w * phase;
                    const float x0 = std::max(tx, centre - band);
                    const float x1 = std::min(tx + text_w, centre + band);
                    if (x1 > x0)
                    {
                        const float a = 0.08f + 0.10f * (1.0f - fabsf(phase - 0.5f) * 2.0f);
                        dl->AddRectFilled(ImVec2(x0, title_y), ImVec2(x1, title_y + th * 0.72f),
                                          ui_accent_u32(a), th * 0.36f);
                    }
                }
            }
        }
        ImGui::Dummy(ImVec2(0.0f, (float)rows * (row_h + gap) + ui_px(6.0f)));
        if (ui_animations_enabled())
            ui_anim_request();
    }

    ImGui::Dummy(ImVec2(0.0f, m.space_4));

    if (state.settings.edge_fade_height > 0.5f && ImGui::GetScrollMaxY() > 1.0f)
    {
        ImDrawList *list_dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const float fade_h = std::min(
            ui_px(std::max(52.0f, state.settings.edge_fade_height)), ws.y * 0.14f);
        if (fade_h > 1.0f)
        {
            if (ImGui::GetScrollY() > 1.0f)
                ui_draw_vertical_fade(list_dl, ImVec2(wp.x, wp.y),
                                      ImVec2(wp.x + ws.x, wp.y + fade_h), true, 0.55f);
            ui_draw_vertical_fade(list_dl, ImVec2(wp.x, wp.y + ws.y - fade_h),
                                  ImVec2(wp.x + ws.x, wp.y + ws.y), false, 0.74f);
        }
    }
    ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopID();
}

// The video page takes over the main content area while the current track is
// being watched. Windowed mode keeps the surrounding shell (top bar, sidebar,
// bottom bar) in place; theater/fullscreen mode covers the whole window and
// replaces the regular bottom bar with the immersive playback dock.
static void draw_video_page(AppState &state, MpvPlayer &player, ImVec2 pos, ImVec2 size)
{
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const UiMetrics &m = ui_m();
    const ImVec2 win_pos = pos;
    const ImVec2 win_end(pos.x + size.x, pos.y + size.y);

    // Fade + slight scale, used both for the pop-up and the close.
    static float s_alpha = 0.0f;
    const float target = state.video_active ? 1.0f : 0.0f;
    const float dt = std::min(io.DeltaTime, 0.05f);
    const float step = dt / 0.32f; // ~320 ms: a calmer reveal/hide
    s_alpha = std::clamp(s_alpha + std::clamp(target - s_alpha, -step, step), 0.0f, 1.0f);
    state.video_page_alpha = s_alpha;
    if (s_alpha < 1.0f)
        ui_anim_request();
    const float a = s_alpha * s_alpha * (3.0f - 2.0f * s_alpha); // smoothstep
    const int alpha = (int)(255.0f * a);
    // The picture reveals faster than the page's motion: playback should be
    // visible immediately, while the longer fade/scale settles around it.
    const int image_alpha = (int)(255.0f * std::min(1.0f, s_alpha * 2.4f));

    const float margin = state.video_theater ? m.space_2 : m.space_4;
    const ImVec2 area_min(win_pos.x + margin, win_pos.y + margin);
    const ImVec2 area_max(win_end.x - margin, win_end.y - margin);
    const float avail_w = std::max(1.0f, area_max.x - area_min.x);
    const float avail_h = std::max(1.0f, area_max.y - area_min.y);

    // Letterbox the reported aspect ratio inside the area.
    const float aspect = std::clamp(video_surface().aspect(), 0.2f, 4.0f);
    float img_w = avail_w;
    float img_h = img_w / aspect;
    if (img_h > avail_h)
    {
        img_h = avail_h;
        img_w = img_h * aspect;
    }
    ImVec2 img_min((area_min.x + area_max.x - img_w) * 0.5f,
                   (area_min.y + area_max.y - img_h) * 0.5f);
    ImVec2 img_max(img_min.x + img_w, img_min.y + img_h);

    // The FBO keeps the unscaled letterbox size; the pop-up scale below only
    // changes the on-screen quad, so the texture isn't re-created every
    // animation frame (which used to flash the fallback state).
    int tw = 0, th = 0;
    video_render_target_size(video_surface().aspect(), tw, th);
    video_surface().set_target_size(tw, th);

    // Pop-up scale around the centre (1.0 when fully shown).
    const float scale = 0.94f + 0.06f * a;
    if (scale < 0.9999f)
    {
        const ImVec2 c((img_min.x + img_max.x) * 0.5f, (img_min.y + img_max.y) * 0.5f);
        const ImVec2 half((img_max.x - img_min.x) * 0.5f * scale,
                          (img_max.y - img_min.y) * 0.5f * scale);
        img_min = ImVec2(c.x - half.x, c.y - half.y);
        img_max = ImVec2(c.x + half.x, c.y + half.y);
        img_w = half.x * 2.0f;
        img_h = half.y * 2.0f;
    }

    const bool have_frame = video_surface().has_frame() && video_surface().texture() != 0;
    if (have_frame)
    {
        dl->AddImage(video_surface().texture(), img_min, img_max, ImVec2(0, 0), ImVec2(1, 1),
                     IM_COL32(255, 255, 255, image_alpha));
    }
    else
    {
        dl->AddRectFilled(img_min, img_max, IM_COL32(14, 14, 16, alpha));
        const ImVec2 c((img_min.x + img_max.x) * 0.5f, (img_min.y + img_max.y) * 0.5f - 14.0f * m.layout_scale);
        const bool loading = state.video_loading.load();
        if (loading)
        {
            const float radius = 15.0f * m.layout_scale;
            const float start = (float)ImGui::GetTime() * 4.0f;
            dl->PathClear();
            for (int i = 0; i <= 28; ++i)
            {
                const float ang = start + 4.52f * ((float)i / 28.0f);
                dl->PathLineTo(ImVec2(c.x + cosf(ang) * radius, c.y + sinf(ang) * radius));
            }
            dl->PathStroke(ui_accent_u32(0.95f * a), 0, 2.2f);
            ui_anim_request();
        }
        if (state.video_active || loading)
        {
            const char *msg = "Loading video...";
            const ImVec2 sz = ImGui::CalcTextSize(msg);
            dl->AddText(g_ui_fonts.body, 17.0f * m.text_scale,
                        ImVec2(c.x - sz.x * 0.5f, c.y + 30.0f * m.layout_scale),
                        ui_with_alpha(ui_text_muted_u32(), a), msg);
        }
        if (!state.video_note.empty())
        {
            const ImVec2 note_sz = ImGui::CalcTextSize(state.video_note.c_str());
            dl->AddText(g_ui_fonts.body, 14.0f * m.text_scale,
                        ImVec2(c.x - note_sz.x * 0.5f, c.y + 56.0f * m.layout_scale),
                        ui_with_alpha(ui_text_muted_u32(), a), state.video_note.c_str());
        }
    }

    if (!state.video_active)
        return; // fade-out: the page is not interactive any more

    // Click the picture to pause/resume; double-click toggles theater. Let
    // widgets drawn afterwards (close button, playback dock) overlap this
    // large hit area and receive their own clicks.
    ImGui::SetCursorScreenPos(img_min);
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##video_surface_click", ImVec2(img_w, img_h));
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
        state.video_theater = !state.video_theater;
    else if (ImGui::IsItemClicked(0))
    {
        if (state.playing)
            state.user_pause_requested = true;
        else
            state.user_play_requested = true;
    }

    // In fullscreen, a soft top vignette keeps the title/artist and the exit
    // button legible over bright or busy video frames.
    if (state.video_theater)
    {
        const float top_h = std::max(ui_px(92.0f), size.y * 0.16f);
        const ImVec2 v0(win_pos.x, win_pos.y);
        const ImVec2 v1(win_pos.x + size.x, win_pos.y + top_h);
        const ImU32 top_col = ui_with_alpha(ui_col(ui_c().bg), 0.52f * a);
        const ImU32 bot_col = ui_with_alpha(ui_col(ui_c().bg), 0.0f);
        dl->AddRectFilledMultiColor(v0, v1, top_col, top_col, bot_col, bot_col);
    }

    // Close the page but keep the audio playing. In fullscreen, the button
    // exits fullscreen back to the windowed video page instead.
    const float close_size = 34.0f * m.layout_scale;
    ImGui::SetCursorScreenPos(ImVec2(win_end.x - close_size - m.space_3, win_pos.y + m.space_3));
    if (ui_icon_button("##video_close", UiIcon::Close, close_size, false,
                       IM_COL32(255, 255, 255, alpha),
                       state.video_theater ? "Exit fullscreen (Esc)" : "Back to audio (Esc)"))
    {
        if (state.video_theater)
            state.video_theater = false;
        else
            state.video_close_requested = true;
    }

    // Video title (the matched music video's when there is one), ellipsized
    // against the close button. Fullscreen shows the artist underneath too.
    const float label_x = win_pos.x + m.space_4;
    const float label_w = win_end.x - close_size - m.space_3 * 2.0f - label_x;
    std::string title = state.current_video_title.empty() ? state.current_title
                                                          : state.current_video_title;
    if (title.empty())
        title = "Video";
    if (state.video_theater)
    {
        const float title_fs = 18.0f * m.text_scale;
        const float artist_fs = 13.0f * m.text_scale;
        const float title_line =
            g_ui_fonts.medium->CalcTextSizeA(title_fs, FLT_MAX, 0.0f, "Ag").y;
        const float artist_line =
            g_ui_fonts.body->CalcTextSizeA(artist_fs, FLT_MAX, 0.0f, "Ag").y;
        const bool have_artist = !state.current_artist.empty();
        const float artist_gap = have_artist ? 2.0f * m.layout_scale : 0.0f;
        const float block_h =
            title_line + artist_gap + (have_artist ? artist_line : 0.0f);
        const float block_y =
            win_pos.y + m.space_3 + std::max(0.0f, (close_size - block_h) * 0.5f);
        const std::string title_draw =
            ui_ellipsize(g_ui_fonts.medium, title_fs, title, std::max(0.0f, label_w));
        dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(label_x, block_y),
                    ui_with_alpha(ui_text_u32(), a), title_draw.c_str());
        if (have_artist)
        {
            const std::string artist_draw =
                ui_ellipsize(g_ui_fonts.body, artist_fs, state.current_artist,
                             std::max(0.0f, label_w));
            dl->AddText(g_ui_fonts.body, artist_fs,
                        ImVec2(label_x, block_y + title_line + artist_gap),
                        ui_with_alpha(ui_text_dim_u32(), 0.86f * a), artist_draw.c_str());
        }
    }
    else
    {
        title = ui_ellipsize(g_ui_fonts.medium, 18.0f * m.text_scale, title,
                             std::max(0.0f, label_w));
        dl->AddText(g_ui_fonts.medium, 18.0f * m.text_scale,
                    ImVec2(label_x, win_pos.y + m.space_3 + (close_size - 18.0f * m.text_scale) * 0.5f),
                    ui_with_alpha(ui_text_u32(), a), title.c_str());
    }

    // Theater/fullscreen: the regular bottom bar is hidden by the app loop, so
    // show the immersive glass dock over the picture instead. It fades away
    // while the mouse rests and returns on any input, like immersive lyrics.
    static double s_dock_last_input = 0.0;
    static ImVec2 s_dock_last_mouse(-1.0f, -1.0f);
    static float s_dock_chrome = 1.0f;
    static bool s_dock_active = false;
    if (state.video_theater)
    {
        const double now = ImGui::GetTime();
        if (!s_dock_active)
        {
            s_dock_active = true;
            s_dock_last_input = now;
            s_dock_last_mouse = io.MousePos;
            s_dock_chrome = 1.0f;
        }
        if (io.MousePos.x != s_dock_last_mouse.x || io.MousePos.y != s_dock_last_mouse.y ||
            io.MouseWheel != 0.0f || ImGui::IsMouseClicked(0) ||
            ImGui::IsMouseClicked(1) || ImGui::IsMouseClicked(2))
            s_dock_last_input = now;
        s_dock_last_mouse = io.MousePos;
        const bool motion = ui_animations_enabled();
        const float target = (now - s_dock_last_input < 2.5) ? 1.0f : 0.0f;
        if (!motion)
            s_dock_chrome = target;
        else
        {
            const float dock_dt = std::min(io.DeltaTime, 0.05f);
            const float e = 1.0f - std::exp(-9.0f * dock_dt);
            s_dock_chrome += (target - s_dock_chrome) * e;
            if (std::fabs(target - s_dock_chrome) > 0.002f)
                ui_anim_request();
        }
        const float dock_a = a * s_dock_chrome;
        if (dock_a > 0.003f)
            draw_immersive_playback_dock(state, player, dock_a, motion, nullptr);
    }
    else
    {
        s_dock_active = false;
        s_dock_chrome = 1.0f;
    }
}

void draw_video_fullscreen(AppState &state, MpvPlayer &player)
{
    ImGuiIO &io = ImGui::GetIO();
    ScopedNoMinSize no_min_size;
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(std::max(1.0f, io.DisplaySize.x),
                                    std::max(1.0f, io.DisplaySize.y)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_backdrop_window_bg());
    ImGui::Begin("VideoTheater", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    draw_video_page(state, player, ImGui::GetWindowPos(), ImGui::GetWindowSize());
    ImGui::End();
}

void draw_main_ui(AppState &state, MpvPlayer &player)
{
    resolve_current_track_links(state);
    const AppLayout layout = ui_compute_layout(state, ImGui::GetIO());
    const UiMetrics &m = ui_m();
    ui_history_sync_active(state);

    // Leaving the video page reveals the list again: replay the same page
    // fade/stagger a tab switch would, so the transition is not a hard cut.
    static bool s_prev_video_page = false;
    const bool video_page_visible = state.video_active || state.video_page_alpha > 0.001f;
    if (s_prev_video_page && !video_page_visible)
    {
        ui_anim_reset_list_reveals();
        ui_bump_page_epoch();
    }
    s_prev_video_page = video_page_visible;

    // Tab changes replay both the content fade and the list stagger, even
    // when the destination tab still has the same tracks as last time.
    static int s_fade_tab = -1;
    const int tab_index = (int)state.current_tab;
    if (s_fade_tab < 0)
        s_fade_tab = tab_index;
    else if (tab_index != s_fade_tab)
    {
        // Leaving Studio flushes any pending songwriting edits immediately
        // instead of waiting for the debounce (the tab may not be reopened).
        if (s_fade_tab == (int)Tab::Studio && state.studio_project_loaded &&
            state.studio_project_dirty)
            save_song_project(state.studio_project);
        s_fade_tab = tab_index;
        ui_anim_reset_list_reveals();
        ui_bump_page_epoch();
    }

    // Ending a search by deleting the text (not Esc) also re-reveals the
    // underlying page; the old frame-gap heuristic caught that, so bump the
    // epoch on the search-cleared transition too.
    static bool s_had_search = false;
    const bool has_search = state.search_buffer[0] != '\0';
    if (s_had_search && !has_search)
        ui_bump_page_epoch();
    s_had_search = has_search;

    ScopedNoMinSize no_min_size;
    ImGui::SetNextWindowPos(layout.body_pos);
    ImGui::SetNextWindowSize(layout.body_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui_backdrop_window_bg());
    ImGui::Begin("MainContent", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    // Deferred playlist context-menu actions (sidebar and Playlists tab) run
    // in this window so rename/export popups share its ID scope.
    ui_playlist_context_tick(state);
    ui_artist_open_tick(state);

    // While a video is on screen it owns the main area, not the whole body: a
    // docked lyrics panel keeps its place beside the picture, so a music video
    // and its lyrics can be watched together. Theater mode still takes the
    // full width, and an undocked lyrics panel (too narrow to dock) keeps its
    // existing full-body takeover. The rest of the window (top bar, sidebar,
    // bottom bar) is untouched.
    const float lyrics_w = layout.lyrics_open ? layout.lyrics_w : 0.0f;
    const bool lyrics_only = layout.lyrics_open && !layout.lyrics_docked;
    const float list_w = (layout.lyrics_open && layout.lyrics_docked)
                             ? std::max(0.0f, layout.body_size.x - lyrics_w - layout.gap)
                             : layout.body_size.x;

    if (state.video_active || state.video_page_alpha > 0.001f)
    {
        draw_video_page(state, player, ImGui::GetWindowPos(),
                        ImVec2(list_w, layout.body_size.y));
        if (layout.lyrics_open && layout.lyrics_docked)
        {
            ImGui::SetCursorPos(ImVec2(layout.body_size.x - lyrics_w, 0.0f));
            ui_kbd::scope_begin("lyrics");
            draw_lyrics_panel(state, player, layout.lyrics_w, layout.body_size.y);
            ui_kbd::scope_end();
        }
        ImGui::End();
        return;
    }

    const bool single_panel = state.current_tab == Tab::Settings ||
                              state.current_tab == Tab::Radio ||
                              state.current_tab == Tab::Queue ||
                              state.current_tab == Tab::Party ||
                              state.current_tab == Tab::Podcasts ||
                              state.current_tab == Tab::Playlists ||
                              state.current_tab == Tab::Albums ||
                              state.current_tab == Tab::Artists ||
                              state.current_tab == Tab::Stats ||
                              state.current_tab == Tab::Album ||
                              state.current_tab == Tab::Artist ||
                              state.current_tab == Tab::YouTube ||
                              state.current_tab == Tab::Studio;

    // Divider between the list and a docked lyrics panel: drag to resize.
    // The new width is persisted through settings.json on release.
    if (layout.lyrics_open && layout.lyrics_docked && layout.gap > 0.0f)
    {
        const float hx = list_w;
        const float hw = layout.gap;
        ImGui::SetCursorPos(ImVec2(hx, 0.0f));
        ImGui::InvisibleButton("##lyrics_resize", ImVec2(hw, layout.body_size.y));
        const bool hov = ImGui::IsItemHovered();
        const bool act = ImGui::IsItemActive();
        if (hov || act)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (act)
        {
            const float mouse_x = ImGui::GetIO().MousePos.x - ImGui::GetWindowPos().x;
            float new_w = layout.body_size.x - mouse_x;
            new_w = std::max(layout.lyrics_min_w, std::min(layout.lyrics_max_w, new_w));
            const float scale = std::max(0.001f, ui_m().layout_scale);
            state.settings.lyrics_panel_width = new_w / scale;
        }
        if (ImGui::IsItemDeactivated())
            save_settings(state.settings);

        const bool lit = hov || act;
        const float cx = ImGui::GetWindowPos().x + hx + hw * 0.5f;
        if (lit)
        {
            const float half = ui_px(act ? 1.5f : 1.0f);
            const float y0 = ImGui::GetWindowPos().y + ui_px(14.0f);
            const float y1 = ImGui::GetWindowPos().y + layout.body_size.y - ui_px(14.0f);
            ImGui::GetWindowDrawList()->AddRectFilled(
                ImVec2(cx - half, y0), ImVec2(cx + half, y1),
                ui_accent_u32(act ? 0.58f : 0.30f), half);
        }
        else if (state.settings.classic_separators)
        {
            const float y0 = ImGui::GetWindowPos().y + ui_px(4.0f);
            const float y1 = ImGui::GetWindowPos().y + layout.body_size.y - ui_px(4.0f);
            ImGui::GetWindowDrawList()->AddLine(ImVec2(cx, y0), ImVec2(cx, y1),
                                                ui_hairline_u32(), ui_px(1.0f));
        }
    }

    ui_nav_scroll_capture(true);
    if (!lyrics_only && single_panel)
    {
        ImGui::SetCursorPos(ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.content_pad, m.space_3));
        std::string panel_key = "page_" + std::to_string((int)state.current_tab);
        if (state.current_tab == Tab::Album)
            panel_key += "_" + state.album_browse_id;
        else if (state.current_tab == Tab::Artist)
        {
            std::lock_guard<std::recursive_mutex> lock(state.artist_mutex);
            panel_key += "_" + state.artist_browse_id;
        }
        ImGui::PushID(panel_key.c_str());
        const bool scroll_self = state.current_tab == Tab::Settings ||
                                 state.current_tab == Tab::Queue ||
                                 state.current_tab == Tab::Playlists ||
                                 state.current_tab == Tab::Albums ||
                                 state.current_tab == Tab::Artists ||
                                 state.current_tab == Tab::Album ||
                                 state.current_tab == Tab::Artist ||
                                 state.current_tab == Tab::YouTube ||
                                 state.current_tab == Tab::Studio;
        ImGui::BeginChild("PageContent", ImVec2(list_w, layout.body_size.y),
                          ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
        if (!scroll_self)
        {
            smooth_scroll_child();
            ui_scroll_top_begin();
        }

        {
            std::string htitle, hsub;
            if (page_heading_for_state(state, htitle, hsub))
                ui_draw_page_heading(htitle.c_str(), hsub.empty() ? nullptr : hsub.c_str());
        }

        if (state.current_tab == Tab::Settings)
            draw_settings_panel(state);
        else if (state.current_tab == Tab::Radio)
            draw_radio_panel(state);
        else if (state.current_tab == Tab::Queue)
            draw_queue_panel(state, player);
        else if (state.current_tab == Tab::Party)
            draw_party_panel(state);
        else if (state.current_tab == Tab::Podcasts)
            draw_podcasts_panel(state);
        else if (state.current_tab == Tab::Playlists)
            draw_playlists_panel(state);
        else if (state.current_tab == Tab::Albums)
            draw_albums_panel(state);
        else if (state.current_tab == Tab::Album)
            draw_album_panel(state);
        else if (state.current_tab == Tab::Artists)
            draw_artists_panel(state);
        else if (state.current_tab == Tab::Artist)
            draw_artist_panel(state);
        else if (state.current_tab == Tab::Stats)
            draw_stats_panel(state);
        else if (state.current_tab == Tab::YouTube)
            draw_youtube_panel(state);
        else if (state.current_tab == Tab::Studio)
            draw_studio_panel(state, player);

        ui_draw_scroll_edge_fades(state.settings.edge_fade_height);
        if (state.current_tab != Tab::Queue &&
            state.settings.edge_fade_height > 0.5f && ImGui::GetScrollMaxY() > 1.0f)
        {
            ImDrawList *pdl = ImGui::GetWindowDrawList();
            const ImVec2 pwp = ImGui::GetWindowPos();
            const ImVec2 pws = ImGui::GetWindowSize();
            const float fade_h = std::min(
                ui_px(std::max(44.0f, state.settings.edge_fade_height)), pws.y * 0.14f);
            if (fade_h > 1.0f)
            {
                if (ImGui::GetScrollY() > 1.0f)
                    ui_draw_vertical_fade(pdl, ImVec2(pwp.x, pwp.y),
                                          ImVec2(pwp.x + pws.x, pwp.y + fade_h), true, 0.52f);
                ui_draw_vertical_fade(pdl, ImVec2(pwp.x, pwp.y + pws.y - fade_h),
                                      ImVec2(pwp.x + pws.x, pwp.y + pws.y), false, 0.72f);
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
        ImGui::PopStyleVar();
    }
    else if (!lyrics_only)
    {
        draw_list_page(state, layout, list_w);
    }
    ui_nav_scroll_capture(false);

    if (layout.lyrics_open)
    {
        if (lyrics_only)
        {
            ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
            ui_kbd::scope_begin("lyrics");
            draw_lyrics_panel(state, player, layout.body_size.x, layout.body_size.y);
            ui_kbd::scope_end();
        }
        else
        {
            ImGui::SetCursorPos(ImVec2(layout.body_size.x - lyrics_w, 0.0f));
            ui_kbd::scope_begin("lyrics");
            draw_lyrics_panel(state, player, layout.lyrics_w, layout.body_size.y);
            ui_kbd::scope_end();
        }
    }

    ImGui::End();
}
