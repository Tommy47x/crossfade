#include "tasks.h"
#include "tunables.h"
#include "ui.h"
#include "ui_backdrop.h"
#include "ui_hero.h"
#include "texture.h"
#include "ui_components.h"
#include "ui_icons.h"
#include "ui_kbd.h"
#include "ui_notify.h"
#include "ui_theme.h"
#include "ytdlp.h"
#include "local_audio.h"
#include "paths.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{


struct RadioSeed
{
    Track track;
    int plays = 0;        // display/hero count (recent when recency data exists)
    int recent_plays = 0; // plays inside the recency window
    double recent_score = 0.0;
    int64_t last_ts = 0;
};

// Radio's motion clocks mirror the Stats page: one start stamp drives the
// hero pop, the seed-tile stagger and the section fades, and in_view() keeps
// lower sections from animating until they scroll into the viewport.
using RadioAnim = UiPageAnim;



// ----------------------------------------------------------------------
// Artwork / text helpers
// ----------------------------------------------------------------------



// ----------------------------------------------------------------------
// Seed collection: most-played first, with graceful fallbacks so a fresh
// account still gets a station from Liked / History / recommendations.
// ----------------------------------------------------------------------
static void ensure_thumb(Track &t)
{
    if (t.thumbnail_url.empty() && !t.id.empty())
        t.thumbnail_url = "https://img.youtube.com/vi/" + t.id + "/hqdefault.jpg";
}

static void merge_meta(std::unordered_map<std::string, Track> &meta, const Track &t)
{
    if (t.id.empty())
        return;
    auto it = meta.find(t.id);
    if (it == meta.end())
    {
        meta.emplace(t.id, t);
        return;
    }
    Track &d = it->second;
    if (d.title.empty()) d.title = t.title;
    if (d.artist.empty()) d.artist = t.artist;
    if (d.artist_id.empty()) d.artist_id = t.artist_id;
    if (d.album.empty()) d.album = t.album;
    if (d.album_id.empty()) d.album_id = t.album_id;
    if (d.thumbnail_url.empty()) d.thumbnail_url = t.thumbnail_url;
    if (d.duration_sec == 0) d.duration_sec = t.duration_sec;
}

static std::vector<RadioSeed> collect_radio_seeds(const AppState &state)
{
    std::unordered_map<std::string, Track> meta;
    std::unordered_map<std::string, int> plays;
    std::unordered_map<std::string, int> recent_plays;
    std::unordered_map<std::string, double> recent_score;
    std::unordered_map<std::string, int64_t> last_ts;

    // Seeds rotate with recent listening instead of freezing on all-time
    // totals: the play log carries timestamps, so weigh plays by age (7-day
    // half-life inside a 30-day window). Ranking falls back to all-time totals
    // when the log has no usable timestamps or no recent plays.
    const int64_t now = (int64_t)std::time(nullptr);
        
    for (const auto &ev : state.play_log)
    {
        if (ev.id.empty())
            continue;
        Track t;
        t.id = ev.id;
        t.title = ev.title;
        t.artist = ev.artist;
        t.thumbnail_url = ev.thumbnail_url;
        merge_meta(meta, t);
        ++plays[ev.id];
        if (ev.ts > 0)
        {
            int64_t &last = last_ts[ev.id];
            if (ev.ts > last)
                last = ev.ts;
            const int64_t age = now - ev.ts;
            if (age >= 0 && age <= ((int64_t)tunable_int("radio.recency_days") * 86400))
            {
                ++recent_plays[ev.id];
                const double days = (double)age / 86400.0;
                recent_score[ev.id] += std::pow(0.5, days / ((double)tunable("radio.half_life_days")));
            }
        }
    }

    // play_counts is the all-time total and survives the play_log ring cap.
    for (const auto &kv : state.play_counts)
    {
        if (kv.first.empty())
            continue;
        int &p = plays[kv.first];
        p = std::max(p, kv.second);
    }

    for (const auto &t : state.liked_tracks)
        merge_meta(meta, t);
    for (const auto &t : state.playback_history)
        merge_meta(meta, t);
    for (const auto &t : state.downloaded_tracks)
        merge_meta(meta, t);
    for (const auto &t : state.stats.tracks)
        merge_meta(meta, t);
    if (auto recs = std::atomic_load(&state.recommendations))
        for (const auto &t : *recs)
            merge_meta(meta, t);

    auto make_seed = [&](const std::string &id, int all_time) {
        RadioSeed s;
        s.plays = all_time;
        auto rp = recent_plays.find(id);
        if (rp != recent_plays.end())
            s.recent_plays = rp->second;
        auto rs = recent_score.find(id);
        if (rs != recent_score.end())
            s.recent_score = rs->second;
        auto lt = last_ts.find(id);
        if (lt != last_ts.end())
            s.last_ts = lt->second;
        return s;
    };

    std::vector<RadioSeed> out;
    out.reserve(plays.size());
    for (const auto &kv : plays)
    {
        // Local files have no YouTube video id to seed a station with.
        if (is_local_track_id(kv.first))
            continue;
        auto it = meta.find(kv.first);
        if (it == meta.end() || it->second.title.empty())
            continue;
        Track t = it->second;
        ensure_thumb(t);
        RadioSeed s = make_seed(kv.first, kv.second);
        s.track = std::move(t);
        out.push_back(std::move(s));
    }

    if (out.empty())
    {
        // No play counts yet: seed from the nearest thing to taste.
        auto add = [&](const std::vector<Track> &v) {
            for (const auto &src : v)
            {
                if (src.id.empty() || is_local_track_id(src.id) || src.title.empty())
                    continue;
                Track t = src;
                ensure_thumb(t);
                int p = 0;
                auto pit = plays.find(t.id);
                if (pit != plays.end())
                    p = pit->second;
                RadioSeed s = make_seed(t.id, p);
                s.track = std::move(t);
                out.push_back(std::move(s));
            }
        };
        add(state.liked_tracks);
        add(state.playback_history);
        if (auto recs = std::atomic_load(&state.recommendations))
            add(*recs);
    }

    const bool any_recent =
        std::any_of(recent_plays.begin(), recent_plays.end(),
                    [](const std::pair<const std::string, int> &kv) { return kv.second > 0; });

    std::sort(out.begin(), out.end(), [any_recent](const RadioSeed &a, const RadioSeed &b) {
        if (any_recent)
        {
            if (a.recent_score != b.recent_score)
                return a.recent_score > b.recent_score;
            if (a.recent_plays != b.recent_plays)
                return a.recent_plays > b.recent_plays;
            if (a.last_ts != b.last_ts)
                return a.last_ts > b.last_ts;
        }
        if (a.plays != b.plays)
            return a.plays > b.plays;
        if (a.track.title != b.track.title)
            return a.track.title < b.track.title;
        return a.track.id < b.track.id;
    });

    // De-duplicate while keeping the sorted order.
    std::vector<RadioSeed> unique;
    unique.reserve(std::min(out.size(), (size_t)tunable_int("radio.max_seeds")));
    std::unordered_map<std::string, bool> seen;
    for (auto &s : out)
    {
        if (s.track.id.empty() || seen.count(s.track.id))
            continue;
        seen[s.track.id] = true;
        unique.push_back(std::move(s));
        if ((int)unique.size() >= tunable_int("radio.max_seeds"))
            break;
    }
    // In recency mode the tiles (and the hero's "N plays") show recent play
    // counts, which is what explains the ordering. All-time totals remain the
    // fallback when the log carries no timestamps.
    if (any_recent)
        for (RadioSeed &s : unique)
            s.plays = s.recent_plays;
    return unique;
}

// collect_radio_seeds() walks the whole listening history, every saved list
// and both remote feeds; that is far too much work to repeat per frame.
// The result is memoized and only recomputed when a cheap signature of the
// underlying data (list sizes + dirty flags) changes.
static std::vector<RadioSeed> radio_seeds_cached(const AppState &state)
{
    static std::vector<RadioSeed> s_cache;
    static size_t s_sig = 0;
    static bool s_valid = false;

    size_t sig = 0;
    auto mix = [&sig](size_t v) { sig = sig * 1000003u + v; };
    mix(state.play_log.size());
    // The log is a ring: at the cap its size stops changing, so include the
    // newest timestamp to notice fresh plays.
    mix(state.play_log.empty() ? 0 : (size_t)state.play_log.back().ts);
    mix(state.play_counts.size());
    mix(state.liked_tracks.size());
    mix(state.playback_history.size());
    mix(state.downloaded_tracks.size());
    mix(state.stats.tracks.size());
    if (auto rec = std::atomic_load(&state.recommendations))
        mix(rec->size());
    mix(state.stats_dirty ? 1 : 0);

    if (s_valid && sig == s_sig)
        return s_cache;
    s_cache = collect_radio_seeds(state);
    s_sig = sig;
    s_valid = true;
    return s_cache;
}

// ----------------------------------------------------------------------
// Cache (<config>/radio_last.cache)
// Line 1: seed metadata, tab separated. Line 2: track array JSON.
// ----------------------------------------------------------------------
static std::string radio_cache_path()
{
    return p100_config_path("radio_last.cache");
}

static std::string radio_json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
                out += (char)c;
            break;
        }
    }
    return out;
}

static std::string cache_field(std::string s)
{
    for (char &c : s)
        if (c == '\t' || c == '\n' || c == '\r')
            c = ' ';
    return s;
}

static void save_radio_cache(const Track &seed, int plays, const std::vector<Track> &tracks)
{
    if (seed.id.empty() || tracks.empty())
        return;

    const std::string path = radio_cache_path();
    p100_clear_stray_dir(path);
    const std::string dir = p100_parent_dir(path);
    mkdir(dir.c_str(), 0755);

    std::ofstream out(path);
    if (!out)
        return;

    out << cache_field(seed.id) << '\t' << cache_field(seed.title) << '\t'
        << cache_field(seed.artist) << '\t' << cache_field(seed.thumbnail_url) << '\t'
        << plays << '\n';

    out << "[";
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        const Track &t = tracks[i];
        if (i)
            out << ",";
        out << "{\"id\":\"" << radio_json_escape(t.id)
            << "\",\"title\":\"" << radio_json_escape(t.title)
            << "\",\"artist\":\"" << radio_json_escape(t.artist)
            << "\",\"artist_id\":\"" << radio_json_escape(t.artist_id)
            << "\",\"album\":\"" << radio_json_escape(t.album)
            << "\",\"album_id\":\"" << radio_json_escape(t.album_id)
            << "\",\"track_number\":" << t.track_number
            << ",\"thumbnail_url\":\"" << radio_json_escape(t.thumbnail_url)
            << "\",\"duration_sec\":" << t.duration_sec
            << ",\"url\":\"" << radio_json_escape(t.url) << "\"}";
    }
    out << "]\n";
}

static bool load_radio_cache(AppState &state)
{
    std::ifstream in(radio_cache_path());
    if (!in.good())
        return false;

    std::string meta_line;
    std::string json_line;
    if (!std::getline(in, meta_line) || !std::getline(in, json_line))
        return false;

    std::vector<std::string> parts;
    size_t begin = 0;
    while (true)
    {
        const size_t tab = meta_line.find('\t', begin);
        if (tab == std::string::npos)
        {
            parts.push_back(meta_line.substr(begin));
            break;
        }
        parts.push_back(meta_line.substr(begin, tab - begin));
        begin = tab + 1;
    }
    if (parts.size() < 5 || parts[0].empty())
        return false;
    // Older builds could cache a local file as the seed; ignore that station.
    if (is_local_track_id(parts[0]))
        return false;

    auto tracks = parse_track_array(json_line);
    if (tracks.empty())
        return false;

    state.radio_seed_id = parts[0];
    state.radio_seed_title = parts[1];
    state.radio_seed_artist = parts[2];
    state.radio_seed_thumbnail_url = parts[3];
    state.radio_seed_plays = std::max(0, atoi(parts[4].c_str()));
    if (state.radio_seed_thumbnail_url.empty())
    {
        Track s;
        s.id = state.radio_seed_id;
        ensure_thumb(s);
        state.radio_seed_thumbnail_url = s.thumbnail_url;
    }

    for (auto &t : tracks)
        ensure_thumb(t);

    std::atomic_store(&state.radio_results,
                      std::make_shared<const std::vector<Track>>(std::move(tracks)));
    state.radio_loading = false;
    state.radio_failed = false;
    return true;
}

static Track seed_from_state(const AppState &state)
{
    Track t;
    t.id = state.radio_seed_id;
    t.title = state.radio_seed_title;
    t.artist = state.radio_seed_artist;
    t.thumbnail_url = state.radio_seed_thumbnail_url;
    if (!t.id.empty())
    {
        ensure_thumb(t);
        t.url = "https://www.youtube.com/watch?v=" + t.id;
    }
    return t;
}

static void begin_station(AppState &state, const Track &seed, int plays, bool switch_tab)
{
    if (seed.id.empty() || is_local_track_id(seed.id))
        return;

    const uint64_t token = state.radio_request.fetch_add(1) + 1;

    Track seed_copy = seed;
    ensure_thumb(seed_copy);

    state.radio_seed_id = seed_copy.id;
    state.radio_seed_title = seed_copy.title;
    state.radio_seed_artist = seed_copy.artist;
    state.radio_seed_thumbnail_url = seed_copy.thumbnail_url;
    state.radio_seed_plays = std::max(0, plays);

    std::atomic_store(&state.radio_results,
                      std::make_shared<const std::vector<Track>>());
    state.radio_failed = false;
    state.radio_loading = true;
    state.repaint_requested = true;

    if (switch_tab)
    {
        ui_invalidate_forward(state);
        state.current_tab = Tab::Radio;
    }

    tasks::spawn("radio-build", [&state, seed_copy, plays, token]() {
        std::vector<Track> results;
        bool ok = false;
        try
        {
            results = fetch_radio(seed_copy.id);
            ok = !results.empty();
        }
        catch (...)
        {
            ok = false;
        }

        // A newer seed was chosen while this one was in flight: drop it.
        if (token != state.radio_request.load())
            return;

        if (ok)
        {
            for (auto &t : results)
            {
                ensure_thumb(t);
                if (t.url.empty() && !t.id.empty())
                    t.url = "https://www.youtube.com/watch?v=" + t.id;
            }
            prefetch_urls_for_serial(results, (size_t)tunable_int("radio.prefetch_count"), &state.radio_request, token);
            save_radio_cache(seed_copy, plays, results);
        }

        std::atomic_store(&state.radio_results,
                          std::make_shared<const std::vector<Track>>(std::move(results)));
        state.radio_failed = !ok;
        state.radio_loading = false;
        state.repaint_requested = true;
    });
}

// ----------------------------------------------------------------------
// Loading skeleton
// ----------------------------------------------------------------------
static void draw_radio_skeleton(const UiMetrics &m, float avail, double now)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float art = ui_elem("list_thumb", 46.0f);
    const float title_line = 21.0f * m.text_scale * 1.22f;
    const float meta_line = 16.0f * m.text_scale * 1.24f;
    const float row_h = std::max(art, title_line + m.space_1 + meta_line) + m.row_pad_y * 2.0f;
    const float gap = m.row_gap;
    const int rows = 6;
    const float text_x = origin.x + m.row_pad_x + art + m.space_3;
    const float text_w = std::max(1.0f, avail - (text_x - origin.x) - m.row_pad_x - 60.0f);
    const float anim = ui_animations_enabled() ? 1.0f : 0.0f;

    for (int i = 0; i < rows; ++i)
    {
        const float y = origin.y + (float)i * (row_h + gap);
        const float ay = y + (row_h - art) * 0.5f;
        const float title_y = y + (row_h - (title_line + m.space_1 + meta_line)) * 0.5f;
        const float breath = 0.5f + 0.5f * sinf((float)now * 1.8f + (float)i * 0.7f);
        const float base_a = anim > 0.0f ? 0.030f + 0.024f * breath : 0.045f;

        dl->AddRectFilled(ImVec2(origin.x + m.row_pad_x, ay),
                          ImVec2(origin.x + m.row_pad_x + art, ay + art),
                          ui_overlay_u32(base_a), m.radius_sm);
        dl->AddRectFilled(ImVec2(text_x, title_y),
                          ImVec2(text_x + text_w, title_y + title_line * 0.72f),
                          ui_overlay_u32(base_a),
                          title_line * 0.36f);
        dl->AddRectFilled(ImVec2(text_x, title_y + title_line + m.space_1),
                          ImVec2(text_x + text_w * 0.58f,
                                 title_y + title_line + m.space_1 + meta_line * 0.65f),
                          ui_overlay_u32(base_a * 0.8f),
                          meta_line * 0.32f);

        if (anim > 0.0f)
        {
            const float phase = fmodf((float)now * 0.42f + (float)i * 0.17f, 1.55f) - 0.25f;
            if (phase > 0.0f && phase < 1.0f)
            {
                const float band = art * 0.20f;
                const float centre = origin.x + m.row_pad_x + art * phase;
                const float x0 = std::max(origin.x + m.row_pad_x, centre - band);
                const float x1 = std::min(origin.x + m.row_pad_x + art, centre + band);
                if (x1 > x0)
                    dl->AddRectFilled(ImVec2(x0, ay), ImVec2(x1, ay + art),
                                      ui_accent_u32(0.10f + 0.10f * (1.0f - fabsf(phase - 0.5f) * 2.0f)),
                                      m.radius_sm);
            }
        }
    }

    ImGui::Dummy(ImVec2(avail, (float)rows * (row_h + gap) + m.space_2));
    if (ui_animations_enabled())
        ui_anim_request();
}

} // namespace

// ----------------------------------------------------------------------
// Public entry points
// ----------------------------------------------------------------------
void ui_radio_init(AppState &state)
{
    if (load_radio_cache(state))
    {
        auto snapshot = std::atomic_load(&state.radio_results);
        if (snapshot)
            prefetch_urls_for_serial(*snapshot, (size_t)tunable_int("radio.prefetch_count"), &state.radio_request,
                                     state.radio_request.load());
        return;
    }

    auto seeds = radio_seeds_cached(state);
    if (!seeds.empty())
        begin_station(state, seeds.front().track, seeds.front().plays, false);
}

void start_radio_from_track(AppState &state, const Track &seed)
{
    if (seed.id.empty())
        return;
    begin_station(state, seed, play_count_for(state, seed.id), true);
}

void draw_radio_panel(AppState &state)
{
    const UiMetrics &m = ui_m();
    const double now = ImGui::GetTime();

    std::vector<RadioSeed> seeds = radio_seeds_cached(state);
    auto tracks = std::atomic_load(&state.radio_results);
    bool loading = state.radio_loading.load();
    bool failed = state.radio_failed.load();

    // First visit (or no cache yet): build a station from the top seed.
    if (state.radio_seed_id.empty() && !loading && !failed && !seeds.empty())
    {
        begin_station(state, seeds.front().track, seeds.front().plays, false);
        tracks = std::atomic_load(&state.radio_results);
        loading = state.radio_loading.load();
        failed = state.radio_failed.load();
    }

    // Replay the page intro whenever the tab reappears. A new seed gets its
    // own hero clock so the already-visible seed grid does not blink out.
    static uint64_t s_last_epoch = (uint64_t)-1;
    static double s_start = 0.0;
    static double s_station_start = 0.0;
    static std::string s_seed;
    if (s_last_epoch != ui_page_epoch())
    {
        s_start = now;
        s_station_start = now;
    }
    if (s_seed != state.radio_seed_id)
    {
        s_seed = state.radio_seed_id;
        s_station_start = now;
    }
    s_last_epoch = ui_page_epoch();
    if (s_start <= 0.0)
        s_start = now;
    if (s_station_start <= 0.0)
        s_station_start = now;

    RadioAnim anim;
    anim.now = now;
    anim.start = s_start;
    RadioAnim hero_anim;
    hero_anim.now = now;
    hero_anim.start = s_station_start;
    if (ui_animations_enabled() &&
        (float)(anim.now - anim.start) < ui_anim_delay(1.0f) + ui_anim_duration(0.9f))
        ui_anim_request();

    // Keep the station list behind the seed-card intro. The last tile starts
    // at 0.30 + (n-1)*0.035 and takes 0.48s; add a small breath before the
    // list header appears. On a later seed click the page clock is old, so
    // this delay is already in the past and new tracks do not feel laggy.
    const float seed_last_delay = seeds.empty()
                                      ? 0.0f
                                      : 0.30f + (float)(seeds.size() - 1) * 0.035f;
    const float seed_done_base = seeds.empty()
                                     ? 0.44f
                                     : seed_last_delay + 0.10f;

    auto header = [&](const char *title, const char *meta, const char *action, float delay) {
        const ImVec2 p = ImGui::GetCursorPos();
        const float sy = ImGui::GetCursorScreenPos().y;
        const float t = anim.stagger(delay, 0.5f) * anim.in_view(sy, 100.0f);
        const float off = (1.0f - t) * ui_anim_offset(12.0f);
        ImGui::SetCursorPosY(p.y + off);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, t);
        if (action && *action)
            ui_push_small();
        const bool clicked = ui_section_header(title, meta, action);
        if (action && *action)
            ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - off);
        return clicked;
    };

    if (state.radio_seed_id.empty() && seeds.empty())
    {
        ui_empty_state(UiIcon::Radio, "No station yet",
                       "Play a few songs and Radio will build itself from your recent listening");
        return;
    }

    const float avail = ImGui::GetContentRegionAvail().x;

    // ------------------------------------------------------------------
    // Hero: seed artwork, station identity, live status and actions.
    // ------------------------------------------------------------------
    std::string station_title;
    if (!state.radio_seed_artist.empty())
        station_title = state.radio_seed_artist + " Radio";
    else if (!state.radio_seed_title.empty())
        station_title = state.radio_seed_title + " Radio";
    else
        station_title = "Your Radio";

    std::string seed_line;
    if (!state.radio_seed_title.empty())
    {
        seed_line = "Seeded by " + state.radio_seed_title;
        if (state.radio_seed_plays > 0)
            seed_line += "  \xC2\xB7  " + std::to_string(state.radio_seed_plays) +
                         (state.radio_seed_plays == 1 ? " play" : " plays");
    }
    else
        seed_line = "Built from your listening";

    const int n_tracks = tracks ? (int)tracks->size() : 0;
    std::vector<UiHeroChip> chips;
    chips.push_back({"ENDLESS", true});
    if (loading && n_tracks == 0)
        chips.push_back({"TUNING IN", false});
    else if (failed && n_tracks == 0)
        chips.push_back({"NO SIGNAL", false});
    else
        chips.push_back({std::to_string(n_tracks) + (n_tracks == 1 ? " TRACK" : " TRACKS"), false});
    if (!loading && !failed && tracks && !tracks->empty())
    {
        const std::string dur = ui_format_duration(ui_tracks_duration(*tracks));
        if (!dur.empty())
            chips.push_back({dur, false});
    }

    const bool can_play = tracks && !tracks->empty() && !loading;
    const bool keep_current = !state.current_track_id.empty();
    std::vector<UiHeroAction> actions;
    actions.push_back({keep_current ? "Queue station" : "Play station",
                       keep_current ? UiIcon::Queue : UiIcon::Play, true, can_play,
                       keep_current ? "Queue" : "Play"});
    actions.push_back({"New seed", UiIcon::Shuffle, false, !seeds.empty(), "New"});

    const int clicked = ui_hero("ENDLESS STATION", station_title, seed_line,
                                state.radio_seed_thumbnail_url, UiIcon::Radio, "radio",
                                chips, actions, hero_anim, true,
                                state.settings.hero_backdrop,
                                state.settings.hero_backdrop_strength);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (clicked == 0 && can_play)
    {
        if (keep_current)
        {
            // Replace Up Next with the station while leaving the current song
            // untouched. The main loop builds the queue and prefetches ahead.
            state.radio_queue_apply_requested = true;
            ui_notify(UiNotifyType::Success, "Station queued",
                      "It will continue after the current song.", 5.0f);
            state.repaint_requested = true;
        }
        else
        {
            state.current_playlist_source = PlaylistSource::RADIO;
            ui_play_track(state, (*tracks)[0], 0);
        }
    }
    else if (clicked == 1 && !seeds.empty())
    {
        size_t next = 0;
        for (size_t i = 0; i < seeds.size(); ++i)
            if (seeds[i].track.id == state.radio_seed_id)
            {
                next = (i + 1) % seeds.size();
                break;
            }
        begin_station(state, seeds[next].track, seeds[next].plays, false);
        ui_anim_request();
        return;
    }

    // ------------------------------------------------------------------
    // Start from: recently played seeds (recency-weighted), as tactile
    // artwork tiles.
    // ------------------------------------------------------------------
    if (!seeds.empty())
    {
        const bool has_plays = seeds.front().plays > 0;
        const bool recent_mode = seeds.front().recent_score > 0.0;
        header("Start from",
               has_plays ? (recent_mode ? "Your recent listening" : "Your most played")
                         : "From your library",
               nullptr, 0.24f);

        const float tile_gap = m.space_2;
        const float min_tile = 206.0f * m.layout_scale + tile_gap;
        int cols = std::max(1, std::min(4, (int)((avail + tile_gap) / min_tile)));
        const float tile_w = (avail - tile_gap * (cols - 1)) / cols;
        const float tile_h = 64.0f * m.layout_scale;
        const int rows = ((int)seeds.size() + cols - 1) / cols;

        const ImVec2 grid_origin = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(avail, (float)rows * (tile_h + tile_gap)));

        for (int i = 0; i < (int)seeds.size(); ++i)
        {
            const RadioSeed &seed = seeds[i];
            const int col = i % cols;
            const int row = i / cols;
            const ImVec2 pos(grid_origin.x + col * (tile_w + tile_gap),
                             grid_origin.y + row * (tile_h + tile_gap));
            const bool active = seed.track.id == state.radio_seed_id;

            ImGui::SetCursorScreenPos(pos);
            ImGui::PushID(seed.track.id.c_str());
            const ImGuiID uid = ImGui::GetID("##seed_tile");
            ImGui::InvisibleButton("##seed_tile", ImVec2(tile_w, tile_h));
            const bool hovered = ImGui::IsItemHovered();
            const bool clicked = ImGui::IsItemClicked();
            ImGui::PopID();

            const float hv = ui_pill_hover_value(uid, hovered);
            const float pulse = ui_pill_pulse_value(uid, now, clicked);
            const float t = anim.pop(0.30f + (float)i * 0.035f, 0.48f);

            const float lift2 = -2.0f * hv * m.layout_scale + (1.0f - t) * ui_anim_offset(8.0f);
            const ImVec2 rmin(pos.x, pos.y + lift2);
            const ImVec2 rmax(pos.x + tile_w, pos.y + tile_h + lift2);
            const float alpha = t;

            // Flat seed tile: transparent at rest, with only a quiet tonal
            // lift on hover/active and a soft accent press wash on click.
            const float press = (pulse >= 0.0f && pulse < 1.0f)
                                    ? (1.0f - ui_anim_ease_out(pulse))
                                    : 0.0f;
            if (active)
            {
                dl->AddRectFilled(rmin, rmax,
                                  ui_accent_u32((0.095f + 0.05f * hv + 0.03f * press) * alpha),
                                  m.radius_md);
            }
            else if (hv > 0.004f || press > 0.004f)
            {
                dl->AddRectFilled(rmin, rmax,
                                  ui_overlay_u32((0.040f * hv + 0.035f * press) * alpha),
                                  m.radius_md);
            }

            const float thumb = 44.0f * m.layout_scale;
            const ImVec2 amin(rmin.x + m.space_2, rmin.y + (tile_h - thumb) * 0.5f);
            const ImVec2 amax(amin.x + thumb, amin.y + thumb);
            // Seed cards appear with the tile's pop, not with a second cover
            // fade that briefly exposes the placeholder beneath them.
            // The card pops in as before, but the cover itself must not fade:
            // it arrives at full opacity on the first visible frame.
            ui_draw_cover(dl, seed.track.thumbnail_url, amin, amax, m.radius_sm,
                          t > 0.001f ? 1.0f : 0.0f,
                          UiIcon::Album, "radio", false, true);
            if (hv > 0.01f)
            {
                dl->AddRectFilled(amin, amax, IM_COL32(0, 0, 0, (int)(110.0f * hv * alpha)),
                                  m.radius_sm);
                ui_draw_icon(dl, UiIcon::Play,
                             ImVec2((amin.x + amax.x) * 0.5f, (amin.y + amax.y) * 0.5f),
                             thumb * 0.32f, ui_with_alpha(IM_COL32(255, 255, 255, 255), hv * alpha),
                             1.4f);
            }

            const float play_wr = seed.plays > 0 ? 46.0f * m.layout_scale : 0.0f;
            const float tx = amax.x + m.space_2;
            const float tw = std::max(1.0f, rmax.x - m.space_2 - play_wr - tx);
            const float title_fs = 17.5f * m.text_scale;
            const float meta_fs = 14.5f * m.text_scale;
            const float title_th = title_fs * 1.24f;
            const float meta_th = meta_fs * 1.24f;
            const float ty = rmin.y + (tile_h - (title_th + meta_th)) * 0.5f;

            std::string title = ui_ellipsize(g_ui_fonts.medium, 17.5f,
                                             seed.track.title.empty() ? "Unknown Track" : seed.track.title,
                                             tw);
            std::string meta = ui_ellipsize(g_ui_fonts.body, 14.5f,
                                            seed.track.artist.empty() ? "Unknown Artist" : seed.track.artist,
                                            tw);
            dl->AddText(g_ui_fonts.medium, title_fs, ImVec2(tx, ty),
                        ui_with_alpha(active ? ui_accent_text_u32()
                                             : ui_text_u32(),
                                      0.94f * alpha),
                        title.c_str());
            dl->AddText(g_ui_fonts.body, meta_fs, ImVec2(tx, ty + title_th),
                        ui_with_alpha(ui_text_dim_u32(), 0.94f * alpha), meta.c_str());

            if (seed.plays > 0)
            {
                const std::string count = std::to_string(seed.plays);
                ImVec2 cs = g_ui_fonts.medium->CalcTextSizeA(15.5f * m.text_scale, FLT_MAX, 0.0f,
                                                            count.c_str());
                dl->AddText(g_ui_fonts.medium, 15.5f * m.text_scale,
                            ImVec2(rmax.x - m.space_2 - cs.x,
                                   rmin.y + (tile_h - cs.y) * 0.5f),
                            ui_with_alpha(active ? ui_accent_text_u32() : ui_text_dim_u32(),
                                          (0.82f + 0.18f * hv) * alpha),
                            count.c_str());
            }

            if (hovered)
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (clicked)
            {
                begin_station(state, seed.track, seed.plays, false);
                ui_anim_request();
                return;
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(grid_origin.x,
                                         grid_origin.y + (float)rows * (tile_h + tile_gap) + m.space_4));
    }

// ----------------------------------------------------------------------
// Station queue
// ----------------------------------------------------------------------
    static const char *kSortShort[] = {"Station", "Title", "Artist", "Duration", "Plays"};
    static const char *kSortLong[] = {"Station order", "Title A-Z", "Artist A-Z",
                                      "Duration", "Most played"};
    static int s_radio_sort = 0;
    std::vector<int> display_order;
    const int track_count = tracks ? (int)tracks->size() : 0;
    if (tracks && !tracks->empty())
    {
        display_order.resize(tracks->size());
        for (int i = 0; i < (int)tracks->size(); ++i)
            display_order[i] = i;
        if (s_radio_sort > 0)
        {
            const auto &src = *tracks;
            std::stable_sort(display_order.begin(), display_order.end(),
                             [&](int ai, int bi) {
                                 const Track &a = src[ai];
                                 const Track &b = src[bi];
                                 if (s_radio_sort == 1)
                                 {
                                     std::string at = a.title, bt = b.title;
                                     std::transform(at.begin(), at.end(), at.begin(),
                                                    [](unsigned char c) { return (char)std::tolower(c); });
                                     std::transform(bt.begin(), bt.end(), bt.begin(),
                                                    [](unsigned char c) { return (char)std::tolower(c); });
                                     return at < bt;
                                 }
                                 if (s_radio_sort == 2)
                                 {
                                     std::string aa = a.artist + "\x1f" + a.title;
                                     std::string bb = b.artist + "\x1f" + b.title;
                                     std::transform(aa.begin(), aa.end(), aa.begin(),
                                                    [](unsigned char c) { return (char)std::tolower(c); });
                                     std::transform(bb.begin(), bb.end(), bb.begin(),
                                                    [](unsigned char c) { return (char)std::tolower(c); });
                                     return aa < bb;
                                 }
                                 if (s_radio_sort == 3)
                                     return a.duration_sec < b.duration_sec;
                                 return play_count_for(state, a.id) >
                                        play_count_for(state, b.id);
                             });
        }
        // Sort control above the station list: capsule segmented pill matching
        // the Stats period switcher, right-aligned.
        const float tb_t = anim.stagger(std::max(0.0f, seed_done_base - 0.06f), 0.42f) *
                           anim.in_view(ImGui::GetCursorScreenPos().y, 100.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::clamp(tb_t, 0.0f, 1.0f));
        ImGui::PushID("radio_list_tools");
        const ImVec2 row_origin = ImGui::GetCursorScreenPos();
        const float sort_fs_base = 14.5f;
        const float seg_h = 30.0f * m.layout_scale;
        const float tray_pad = 3.0f * m.layout_scale;
        const float tray_h = seg_h + tray_pad * 2.0f;
        const float sort_pad = 13.0f * m.layout_scale;
        const float sort_icon = 13.0f * m.layout_scale;
        const float sort_gap = 5.0f * m.layout_scale;
        float sort_btn_w = sort_pad * 2.0f + sort_icon;
        for (const char *lbl : kSortShort)
        {
            const std::string text = std::string("Sort: ") + lbl;
            sort_btn_w = std::max(sort_btn_w,
                                  ui_measure_width(g_ui_fonts.medium, sort_fs_base, text) +
                                      sort_pad * 2.0f + sort_icon + sort_gap);
        }
        sort_btn_w = std::min(sort_btn_w, std::max(80.0f * m.layout_scale, avail - tray_pad * 2.0f));
        const float tray_w = sort_btn_w + tray_pad * 2.0f;
        const float tray_x = row_origin.x + avail - tray_w;
        const float tray_y = row_origin.y;
        const float tray_r = tray_h * 0.5f;
        const bool light = ui_theme_is_light();
        ImDrawList *rdl = ImGui::GetWindowDrawList();
        const ImVec2 tp0(tray_x, tray_y);
        const ImVec2 tp1(tray_x + tray_w, tray_y + tray_h);
        rdl->AddRectFilled(tp0, tp1,
                           light ? ui_overlay_u32(0.055f) : ui_overlay_u32(0.045f),
                           tray_r);
        rdl->AddRect(tp0, tp1, ui_with_alpha(ui_border_u32(), 0.75f), tray_r, 0, 1.0f);

        const ImVec2 sp0(tray_x + tray_pad, tray_y + tray_pad);
        ImGui::SetCursorScreenPos(sp0);
        ImGui::InvisibleButton("##radio_sort_btn", ImVec2(sort_btn_w, seg_h));
        const ui_kbd::ItemResult sort_kb = ui_kbd::item(seg_h * 0.5f);
        const bool sort_hov = ImGui::IsItemHovered() || sort_kb.focused;
        const bool sort_clicked = ImGui::IsItemClicked() || sort_kb.activated;
        if (sort_hov)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            rdl->AddRectFilled(sp0, ImVec2(sp0.x + sort_btn_w, sp0.y + seg_h),
                               ui_overlay_u32(0.07f), seg_h * 0.5f);
        }
        const std::string sort_text = std::string("Sort: ") + kSortShort[s_radio_sort];
        std::string sort_draw = ui_ellipsize(
            g_ui_fonts.medium, sort_fs_base, sort_text,
            std::max(1.0f, sort_btn_w - sort_pad * 2.0f - sort_icon - sort_gap));
        const ImVec2 stsz = g_ui_fonts.medium->CalcTextSizeA(sort_fs_base * m.text_scale,
                                                             FLT_MAX, 0.0f, sort_draw.c_str());
        rdl->AddText(g_ui_fonts.medium, sort_fs_base * m.text_scale,
                     ImVec2(sp0.x + sort_pad, sp0.y + (seg_h - stsz.y) * 0.5f),
                     sort_hov || s_radio_sort != 0 ? ui_text_u32() : ui_text_dim_u32(),
                     sort_draw.c_str());
        ui_draw_icon(rdl, UiIcon::ChevronDown,
                     ImVec2(sp0.x + sort_btn_w - sort_pad - sort_icon * 0.5f,
                            sp0.y + seg_h * 0.5f),
                     sort_icon, sort_hov ? ui_text_u32() : ui_text_muted_u32(), 1.5f);
        if (sort_clicked)
            ImGui::OpenPopup("##radio_sort_popup");
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.space_2, m.space_2));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * m.layout_scale));
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radius_md);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, ui_popup_bg());
        ImGui::PushStyleColor(ImGuiCol_Border, ui_c().border_soft);
        ImGui::PushStyleColor(ImGuiCol_Header, ui_accent_u32(0.15f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ui_accent_u32(0.11f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ui_accent_u32(0.18f));
        if (ImGui::BeginPopup("##radio_sort_popup"))
        {
            ui_push_regular(15.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2(m.space_2, m.space_1 + 2.0f * m.layout_scale));
            ImGui::PushStyleColor(ImGuiCol_Text, ui_text_u32());
            for (int i = 0; i < 5; ++i)
            {
                if (ImGui::MenuItem(kSortLong[i], nullptr, s_radio_sort == i))
                    s_radio_sort = i;
            }
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
            ImGui::PopFont();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(4);
        ImGui::PopID();
        ImGui::PopStyleVar();
        ImGui::SetCursorScreenPos(ImVec2(row_origin.x, row_origin.y + tray_h + m.space_3));
    }
    const int visible_count = (int)display_order.size();
    std::string list_meta;
    if (loading && track_count == 0)
        list_meta = "Tuning in...";
    else if (failed && track_count == 0)
        list_meta = "No signal";
    else
    {
        list_meta = std::to_string(track_count) + (track_count == 1 ? " track" : " tracks");
        if (tracks && !tracks->empty())
        {
            const std::string dur = ui_format_duration(ui_tracks_duration(*tracks));
            if (!dur.empty())
                list_meta += "  \xC2\xB7  " + dur;
        }
    }

    const char *refresh_label = (loading || track_count == 0) ? nullptr
                                                               : (avail > 520.0f * m.layout_scale
                                                                      ? "Refresh station"
                                                                      : "Refresh");
    if (refresh_label)
    {
        float need = ui_measure_width(g_ui_fonts.semibold, 22.0f, "Station Tracks");
        if (!list_meta.empty())
            need += m.space_2 + ui_measure_width(g_ui_fonts.body, 20.0f, list_meta);
        need += ui_measure_width(g_ui_fonts.body, 20.0f, refresh_label) + m.space_4 * 2.0f +
                m.space_5;
        if (avail < need)
            refresh_label = nullptr;
    }
    if (header("Station Tracks", list_meta.c_str(), refresh_label, seed_done_base))
    {
        Track seed = seed_from_state(state);
        if (!seed.id.empty())
        {
            begin_station(state, seed, state.radio_seed_plays, false);
            ui_anim_request();
            return;
        }
    }

    if (loading && track_count == 0)
    {
        draw_radio_skeleton(m, avail, now);
    }
    else if (failed && track_count == 0)
    {
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float h = 150.0f * m.layout_scale;
        const float t = anim.stagger(seed_done_base + 0.02f, 0.5f) *
                        anim.in_view(origin.y, 100.0f);
        ImGui::Dummy(ImVec2(avail, h));
        const ImVec2 rmax(origin.x + avail, origin.y + h);
        // Translucent like the rest of the page: an opaque surface fill would
        // punch a flat dark-grey hole into the ambient backdrop.
        dl->AddRectFilled(origin, rmax, ui_with_alpha(ui_overlay_u32(0.05f), t),
                          m.radius_md);
        dl->AddRect(origin, rmax, ui_with_alpha(ui_border_u32(), 0.7f * t), m.radius_md, 0, 1.0f);
        ui_draw_icon(dl, UiIcon::Radio,
                     ImVec2(origin.x + avail * 0.5f, origin.y + 34.0f * m.layout_scale),
                     26.0f * m.layout_scale, ui_with_alpha(ui_text_muted_u32(), t), 1.4f);
        auto centred = [&](const char *text, float base, float y, ImU32 col) {
            ImVec2 ts = g_ui_fonts.body->CalcTextSizeA(base * m.text_scale, FLT_MAX, 0.0f, text);
            dl->AddText(g_ui_fonts.body, base * m.text_scale,
                        ImVec2(origin.x + (avail - ts.x) * 0.5f, y), ui_with_alpha(col, t), text);
        };
        centred("This station lost the signal", 18.0f, origin.y + 52.0f * m.layout_scale,
                ui_text_u32());
        centred("Check your connection and try again", 15.0f, origin.y + 76.0f * m.layout_scale,
                ui_text_muted_u32());

        const float bw = 128.0f * m.layout_scale;
        const float bh = m.control_h;
        if (ui_pill_button("retry_station", "Try again", UiIcon::Shuffle,
                       ImVec2(origin.x + (avail - bw) * 0.5f,
                              origin.y + h - bh - m.space_3),
                       ImVec2(bw, bh), false, t, true))
        {
            Track seed = seed_from_state(state);
            if (!seed.id.empty())
            {
                begin_station(state, seed, state.radio_seed_plays, false);
                ui_anim_request();
                return;
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + h + m.space_3));
        // ImGui requires an item after SetCursor*Pos() when the cursor grows
        // the parent: without this the station-error panel asserts at EndChild.
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }
    else if (tracks && !tracks->empty())
    {
        const std::string reveal_key = "radio:" + state.radio_seed_id;
        const uint64_t token = (uint64_t)std::hash<std::string>{}(state.radio_seed_id);
        double reveal_start = ui_anim_track_list_reveal(reveal_key.c_str(), *tracks, token);

        // Stagger from the first visible row. With the absolute index, a
        // scrolled station made every visible row wait out the full stagger
        // before appearing (see ui_reveal_base()).
        const float radio_pitch = ui_track_row_pitch(ui_elem("list_thumb", 46.0f));
        const int reveal_base = ui_reveal_base(ImGui::GetCursorScreenPos().y, radio_pitch);

        // The seed-card intro gate only applies while the station is below the
        // fold. Returning to a station that is already scrolled down must show
        // its tracks immediately instead of waiting out the hero animation.
        if (ImGui::GetScrollY() <= 1.0f)
        {
            const double seed_gate = s_start + (double)ui_anim_delay(seed_done_base);
            if (seed_gate > reveal_start)
            {
                reveal_start = seed_gate;
                ui_anim_request();
            }
        }

        const bool radio_has_album =
            std::any_of(tracks->begin(), tracks->end(),
                        [](const Track &t) { return !t.album.empty() && t.album != "Unknown Album"; });
        const bool radio_show_album = radio_has_album;
        const bool radio_show_plays = !radio_has_album;
        auto kbd_list = ui_kbd::list_begin("radio_station", visible_count,
                                           radio_pitch, 1);
        for (int i = 0; i < visible_count; ++i)
        {
            const int station_index = display_order[i];
            const Track &track = (*tracks)[station_index];
            TrackRowOptions opt;
            opt.show_rank = true;
            opt.rank = i + 1;
            opt.show_duration = true;
            opt.show_album = radio_show_album;
            opt.show_plays = radio_show_plays;
            opt.art_size = ui_elem("list_thumb", 46.0f);
            opt.reveal_start = reveal_start;
            opt.reveal_index = std::max(0, i - reveal_base);
            opt.auto_play_double_click = false;
            TrackRowResult row = ui_track_row(state, track, i, opt);
            if (row.clicked && !row.double_clicked && !row.ctrl_clicked && !row.shift_clicked)
            {
                state.current_playlist_source = PlaylistSource::RADIO;
                ui_play_track(state, track, station_index);
            }
        }
        ImGui::Dummy(ImVec2(0.0f, m.space_4));
    }

}
