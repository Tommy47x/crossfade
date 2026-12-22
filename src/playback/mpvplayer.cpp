#include "mpvplayer.h"
#include "tunables.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <thread>
#include <utility>

namespace
{
// Audio-only playback. The backend normally hands us a direct stream URL;
// bestaudio is the format choice for the watch-URL fallback.
constexpr const char *kAudioFormat = "bestaudio";
// Music video: AVC first (hardware-decoded on most GPUs), 720p ceiling, and
// a progressive single-file fallback when no separate pair is available.
constexpr const char *kVideoFormat =
    "bv*[vcodec^=avc1][height<=720]+ba/bv*[height<=720]+ba/b[height<=720]";

bool node_number(const mpv_node &node, double &out)
{
    double v = 0.0;
    if (node.format == MPV_FORMAT_DOUBLE)
        v = node.u.double_;
    else if (node.format == MPV_FORMAT_INT64)
        v = (double)node.u.int64;
    else
        return false;
    if (!std::isfinite(v))
        return false;
    out = v;
    return true;
}

const mpv_node *node_map_value(const mpv_node &map, const char *key)
{
    if (map.format != MPV_FORMAT_NODE_MAP || !map.u.list || !key)
        return nullptr;
    for (int i = 0; i < map.u.list->num; ++i)
    {
        const char *k = map.u.list->keys ? map.u.list->keys[i] : nullptr;
        if (k && std::strcmp(k, key) == 0)
            return &map.u.list->values[i];
    }
    return nullptr;
}

double node_map_double(const mpv_node &map, const char *key, double fallback)
{
    const mpv_node *v = node_map_value(map, key);
    double out = 0.0;
    return v && node_number(*v, out) ? out : fallback;
}

std::string node_string(const mpv_node &node)
{
    if (node.format == MPV_FORMAT_STRING && node.u.string)
        return std::string(node.u.string);
    return std::string();
}

bool valid_duration(double duration)
{
    return std::isfinite(duration) && duration > 0.0;
}

// Parse `demuxer-cache-state` seekable ranges, with a forward-buffer fallback
// when the demuxer doesn't expose ranges. The caller frees `cache_node`.
std::vector<BufferedRange> parse_buffered_ranges(const mpv_node &cache_node,
                                                 double duration,
                                                 double current_time,
                                                 double &cache_duration_out)
{
    std::vector<BufferedRange> ranges;
    cache_duration_out = 0.0;
    if (!valid_duration(duration) || cache_node.format != MPV_FORMAT_NODE_MAP)
        return ranges;
    cache_duration_out = node_map_double(cache_node, "demuxer-cache-duration", 0.0);
    if (cache_duration_out <= 0.0)
        cache_duration_out = node_map_double(cache_node, "cache-duration", 0.0);

    const mpv_node *ranges_node = node_map_value(cache_node, "seekable-ranges");
    if (ranges_node && ranges_node->format == MPV_FORMAT_NODE_ARRAY && ranges_node->u.list)
    {
        for (int i = 0; i < ranges_node->u.list->num; ++i)
        {
            const mpv_node &item = ranges_node->u.list->values[i];
            if (item.format != MPV_FORMAT_NODE_MAP || !item.u.list)
                continue;
            double start = 0.0, end = 0.0;
            const mpv_node *sv = node_map_value(item, "start");
            const mpv_node *ev = node_map_value(item, "end");
            if (!sv || !ev || !node_number(*sv, start) || !node_number(*ev, end))
                continue;
            start = std::clamp(start, 0.0, duration);
            end = std::clamp(end, 0.0, duration);
            if (end > start + 0.001)
                ranges.push_back({start, end});
        }
    }
    std::sort(ranges.begin(), ranges.end(), [](const BufferedRange &a, const BufferedRange &b) {
        return a.start < b.start;
    });
    std::vector<BufferedRange> merged;
    for (const BufferedRange &r : ranges)
    {
        if (!merged.empty() && r.start <= merged.back().end + 0.05)
            merged.back().end = std::max(merged.back().end, r.end);
        else
            merged.push_back(r);
    }
    ranges.swap(merged);
    return ranges;
}

std::vector<ChapterMarker> parse_chapters(const mpv_node &chapter_node, double duration)
{
    std::vector<ChapterMarker> chapters;
    if (!valid_duration(duration))
        return chapters;
    if (chapter_node.format != MPV_FORMAT_NODE_ARRAY || !chapter_node.u.list)
        return chapters;
    for (int i = 0; i < chapter_node.u.list->num; ++i)
    {
        const mpv_node &item = chapter_node.u.list->values[i];
        if (item.format != MPV_FORMAT_NODE_MAP || !item.u.list)
            continue;
        double time = 0.0;
        const mpv_node *tv = node_map_value(item, "time");
        if (!tv || !node_number(*tv, time))
            continue;
        if (!std::isfinite(time) || time < 0.0 || time >= duration)
            continue;
        ChapterMarker marker;
        marker.time = time;
        const mpv_node *title = node_map_value(item, "title");
        if (title)
            marker.title = node_string(*title);
        chapters.push_back(std::move(marker));
    }
    std::sort(chapters.begin(), chapters.end(), [](const ChapterMarker &a, const ChapterMarker &b) {
        return a.time < b.time;
    });
    return chapters;
}

bool ranges_cover_track(const std::vector<BufferedRange> &ranges, double duration)
{
    if (ranges.empty() || !valid_duration(duration))
        return false;
    double covered = 0.0;
    for (const BufferedRange &r : ranges)
        covered += std::max(0.0, r.end - r.start);
    return covered >= duration * 0.999;
}
} // namespace

MpvPlayer::MpvPlayer(const std::string &browser, const std::string &ao)
{
    mpv_handle *h = mpv_create();
    mpv.reset(h);

    // Video goes through the render API (VideoSurface) so it can be
    // composited into the ImGui main area. Nothing is decoded by default:
    // `vid=no` keeps audio-only playback exactly as before, and
    // `audio-display=no` stops embedded cover art from becoming a still
    // "video" for music tracks.
    mpv_set_option_string(h, "vo", "libmpv");
    if (!ao.empty())
        mpv_set_option_string(h, "ao", ao.c_str());
    mpv_set_option_string(h, "vid", "no");
    mpv_set_option_string(h, "audio-display", "no");
    mpv_set_option_string(h, "hwdec", "auto-safe");
    // The video page's muted player ran with a shallow cache: each render
    // could wait on the network, which showed up as ~38 ms frame stalls.
    mpv_set_option_string(h, "cache", "yes");
    mpv_set_option_string(h, "cache-secs", "30");
    mpv_set_option_string(h, "demuxer-readahead-secs", "30");
    mpv_set_option_string(h, "demuxer-max-bytes", "67108864");
    mpv_set_option_string(h, "demuxer-max-back-bytes", "33554432");
    mpv_set_option_string(h, "terminal", "no");
    mpv_set_option_string(h, "msg-level", "all=status");

    mpv_set_option_string(h, "ytdl", "yes");
    mpv_set_option_string(h, "ytdl-format", kAudioFormat);
    // Direct googlevideo streams are 403 without a YouTube referrer.
    mpv_set_option_string(h, "referrer", "https://www.youtube.com/");
    mpv_set_option_string(h, "user-agent", "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
    // Note: do not add the user-agent here. mpv's ytdl-raw-options is a
    // comma-separated list and a value containing spaces (the UA string)
    // leaks into --cookies-from-browser, which then fails with
    // "_parse_browser_specification() takes ... but 7 were given". The
    // user-agent option above already applies to mpv's own requests.
    std::string ytdl_opts = "cookies-from-browser=" + browser;
    mpv_set_option_string(h, "ytdl-raw-options", ytdl_opts.c_str());

    // Gapless hand-off only; the app drives its own crossfade ramp. mpv
    // removed the old audio-crossfade property, so don't try to set it.
    mpv_set_option_string(h, "gapless-audio", "yes");

    mpv_initialize(h);

    // Observe the properties hot paths read every frame; the change events
    // are drained by process_events() and folded into the cached atomics.
    mpv_observe_property(h, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(h, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(h, 0, "volume", MPV_FORMAT_DOUBLE);
}

MpvPlayer::~MpvPlayer() = default;

bool MpvPlayer::play(const std::string &url)
{
    audio_enabled = true; // ordinary audio playback always has sound
    if (!set_property("start", "none"))
        return false;
    return load_file(url, false);
}

bool MpvPlayer::play_at(const std::string &url, double start_sec)
{
    audio_enabled = true;
    if (start_sec > 0.02)
    {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.3f", start_sec);
        if (!set_property("start", buf))
            return false;
    }
    else if (!set_property("start", "none"))
        return false;
    return load_file(url, false);
}

bool MpvPlayer::play_video(const std::string &url)
{
    if (!set_property("start", "none"))
        return false;
    return load_file(url, true);
}

void MpvPlayer::set_video_enabled(bool enabled)
{
    // Track selection only: the stream keeps playing, decoding starts or
    // stops, and the render surface simply has no new frames to show.
    set_property("vid", enabled ? "auto" : "no");
}

void MpvPlayer::set_audio_enabled(bool enabled)
{
    audio_enabled = enabled;
    set_property("aid", enabled ? "auto" : "no");
}

bool MpvPlayer::has_video() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int64_t count = 0;
    if (mpv_get_property(mpv.get(), "track-list/count", MPV_FORMAT_INT64, &count) < 0)
        return false;
    for (int64_t i = 0; i < count; ++i)
    {
        const std::string prop = "track-list/" + std::to_string(i) + "/type";
        char *type = nullptr;
        if (mpv_get_property(mpv.get(), prop.c_str(), MPV_FORMAT_STRING, &type) < 0)
            continue;
        const bool video = type && strcmp(type, "video") == 0;
        mpv_free(type);
        if (video)
            return true;
    }
    return false;
}

int MpvPlayer::track_count() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int64_t count = 0;
    if (mpv_get_property(mpv.get(), "track-list/count", MPV_FORMAT_INT64, &count) < 0)
        return 0;
    return (int)count;
}

bool MpvPlayer::is_buffering() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int flag = 0;
    return mpv_get_property(mpv.get(), "paused-for-cache", MPV_FORMAT_FLAG, &flag) >= 0 &&
           flag != 0;
}

bool MpvPlayer::is_paused() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int flag = 0;
    return mpv_get_property(mpv.get(), "pause", MPV_FORMAT_FLAG, &flag) >= 0 && flag != 0;
}

bool MpvPlayer::is_seeking() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int flag = 0;
    return mpv_get_property(mpv.get(), "seeking", MPV_FORMAT_FLAG, &flag) >= 0 && flag != 0;
}

bool MpvPlayer::is_core_idle() const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    int flag = 0;
    return mpv_get_property(mpv.get(), "core-idle", MPV_FORMAT_FLAG, &flag) >= 0 && flag != 0;
}

bool MpvPlayer::load_file(const std::string &url, bool video)
{
    seeked = false; // new file: any prior seek no longer applies
    const bool local_source =
        url.rfind("file://", 0) == 0 || url.find("://") == std::string::npos;
    reset_timeline(local_source, true);
    // Replacing the current file makes mpv report END_FILE reason STOP for it;
    // remember that so process_events() doesn't pass it off as a real stop.
    replacing = true;
    // Direct stream URLs (and local files) must not be handed to mpv's
    // youtube-dl hook, otherwise it tries to "extract" a googlevideo URL and
    // fails with 403. Only genuine YouTube watch URLs need ytdl.
    bool needs_ytdl = (url.find("youtube.com/watch") != std::string::npos) ||
                      (url.find("youtu.be/") != std::string::npos);
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(prop_mutex);
        auto set = [&](const char *name, const char *value) {
            const int r = mpv_set_property_string(mpv.get(), name, value);
            if (r < 0)
                std::fprintf(stderr, "[mpv] set %s failed: %s\n", name,
                             mpv_error_string(r));
            if (r < 0 && rc >= 0)
                rc = r;
        };
        set("ytdl", needs_ytdl ? "yes" : "no");
        set("vid", video ? "auto" : "no");
        set("aid", audio_enabled ? "auto" : "no");
        set("ytdl-format", video ? kVideoFormat : kAudioFormat);
    }
    if (rc < 0)
        return false;
    const char *cmd[] = {"loadfile", url.c_str(), "replace", nullptr};
    const int crc = mpv_command_async(mpv.get(), 0, cmd);
    if (crc < 0)
        std::fprintf(stderr, "[mpv] loadfile failed: %s\n", mpv_error_string(crc));
    return crc >= 0;
}

void MpvPlayer::reset_timeline(bool local_source, bool waiting_for_load)
{
    std::lock_guard<std::mutex> lock(timeline_mutex);
    timeline_state = PlaybackTimeline{};
    timeline_local_source = local_source;
    timeline_waiting_load = waiting_for_load;
    timeline_have_poll = false;
    ++timeline_generation;
}

PlaybackTimeline MpvPlayer::playback_timeline() const
{
    std::lock_guard<std::mutex> lock(timeline_mutex);
    return timeline_state;
}

std::uint64_t MpvPlayer::load_generation() const
{
    std::lock_guard<std::mutex> lock(timeline_mutex);
    return timeline_generation;
}

bool MpvPlayer::set_crossfade(double seconds)
{
    // Legacy API: modern mpv no longer has audio-crossfade (the app performs
    // its own dual-deck gain ramp). Keep the symbol as a harmless no-op.
    (void)seconds;
    return true;
}

void MpvPlayer::set_muted(bool muted)
{
    set_property("mute", muted ? "yes" : "no");
}

bool MpvPlayer::set_speed(double speed)
{
    return set_property("speed", std::to_string(speed));
}

bool MpvPlayer::set_pitch_correction(bool enabled)
{
    return set_property("audio-pitch-correction", enabled ? "yes" : "no");
}

bool MpvPlayer::set_af(const std::string &af)
{
    return set_property("af", af); // empty string clears the filter chain
}

void MpvPlayer::stop()
{
    replacing = false; // a genuine stop: any pending swap marker is void
    // Named array: a compound literal is a temporary, and g++ rejects
    // passing its address (mpv_command_async keeps no reference, so a
    // local is safe — the call copies the vector before returning).
    const char *stop_cmd[] = {"stop", nullptr};
    mpv_command_async(mpv.get(), 0, stop_cmd);
    playing = false;
}

void MpvPlayer::toggle_pause()
{
    const char *pause_cmd[] = {"cycle", "pause", nullptr};
    mpv_command_async(mpv.get(), 0, pause_cmd);
}

bool MpvPlayer::set_paused(bool paused)
{
    // Explicit state set: unlike toggle_pause(), this cannot get out of
    // sync with the UI's belief about playback state (Play/Pause from
    // the button, MPRIS, media keys, session restore, ...).
    std::lock_guard<std::mutex> lock(prop_mutex);
    int flag = paused ? 1 : 0;
    const int rc = mpv_set_property(mpv.get(), "pause", MPV_FORMAT_FLAG, &flag);
    if (rc < 0)
        std::fprintf(stderr, "[mpv] set pause failed: %s\n", mpv_error_string(rc));
    return rc >= 0;
}

bool MpvPlayer::is_playing() const
{
    return playing;
}

void MpvPlayer::set_event_callback(EventCallback cb)
{
    std::lock_guard<std::recursive_mutex> lock(cb_mutex);
    event_cb = std::move(cb);
}

void MpvPlayer::process_events()
{
    bool force_timeline_poll = false;
    while (true)
    {
        mpv_event *event = mpv_wait_event(mpv.get(), 0);
        if (event->event_id == MPV_EVENT_NONE)
            break;

        std::string type;
        switch (event->event_id)
        {
        case MPV_EVENT_START_FILE:
            playing = true;
            replacing = false; // any swap marker is spent by now
            {
                // Keep the local-file flag set by load_file(); clear old
                // ranges/chapters and wait for FILE_LOADED before polling.
                std::lock_guard<std::mutex> lock(timeline_mutex);
                timeline_state = PlaybackTimeline{};
                timeline_waiting_load = true;
                timeline_have_poll = false;
                ++timeline_generation;
            }
            type = "start";
            break;
        case MPV_EVENT_FILE_LOADED:
            // The demuxer has opened the file and the track list is final.
            // START_FILE fires earlier, while the previous file's tracks may
            // still be listed -- callers that inspect track types must wait
            // for this one.
            {
                std::lock_guard<std::mutex> lock(timeline_mutex);
                timeline_waiting_load = false;
            }
            force_timeline_poll = true;
            type = "loaded";
            break;
        case MPV_EVENT_END_FILE:
        {
            // During an audio-crossfade the next file starts before the
            // old one ends, so its END_FILE must not clear the playing
            // flag: ask mpv whether anything is still loaded/playing.
            int idle = 1;
            mpv_get_property(mpv.get(), "idle-active", MPV_FORMAT_FLAG, &idle);
            playing = !idle;
            auto *end = (mpv_event_end_file *)event->data;
            // play() replaces the current file and mpv reports that old file
            // as END_FILE reason STOP. Emitting "stop" for it would mark
            // playback as stopped in the UI, clear the listen timer and -- since
            // the "start" handler re-applies the play/pause intent from
            // g_state.playing -- leave the freshly loaded track paused until
            // the user presses play again. Consume the marker and stay silent.
            if (end->reason == MPV_END_FILE_REASON_STOP && replacing.exchange(false))
                break;
            {
                std::lock_guard<std::mutex> lock(timeline_mutex);
                timeline_state = PlaybackTimeline{};
                timeline_waiting_load = false;
                timeline_have_poll = false;
                ++timeline_generation;
            }
            if (end->reason == MPV_END_FILE_REASON_EOF)
                type = "end";
            else if (end->reason == MPV_END_FILE_REASON_ERROR)
            {
                type = "error";
                if (end->error < 0)
                    type += std::string(":") + mpv_error_string(end->error);
            }
            else
                type = "stop";
        }
        break;
        case MPV_EVENT_PROPERTY_CHANGE:
        {
            auto *prop = (mpv_event_property *)event->data;
            if (prop->format == MPV_FORMAT_DOUBLE && prop->data)
            {
                const double v = *(const double *)prop->data;
                if (strcmp(prop->name, "time-pos") == 0)
                    c_time_pos.store(v, std::memory_order_relaxed);
                else if (strcmp(prop->name, "duration") == 0)
                    c_duration.store(v, std::memory_order_relaxed);
                else if (strcmp(prop->name, "volume") == 0)
                    c_volume.store(v, std::memory_order_relaxed);
            }
            else if (prop->format == MPV_FORMAT_NONE)
            {
                // Property became unavailable (e.g. no file loaded).
                if (strcmp(prop->name, "time-pos") == 0)
                    c_time_pos.store(-1.0, std::memory_order_relaxed);
                else if (strcmp(prop->name, "duration") == 0)
                    c_duration.store(-1.0, std::memory_order_relaxed);
            }
            break;
        }
        default:
            break;
        }

        if (!type.empty())
        {
            std::lock_guard<std::recursive_mutex> lock(cb_mutex);
            if (event_cb)
                event_cb(type);
        }
    }
    poll_timeline(force_timeline_poll);
}

void MpvPlayer::poll_timeline(bool force)
{
    const auto now = std::chrono::steady_clock::now();
    std::uint64_t generation = 0;
    bool local_source = false;
    {
        std::lock_guard<std::mutex> lock(timeline_mutex);
        if (!force)
        {
            if (timeline_waiting_load || !playing.load(std::memory_order_relaxed))
                return;
            if (timeline_have_poll &&
                now - timeline_last_poll < std::chrono::milliseconds(125))
                return;
        }
        timeline_last_poll = now;
        timeline_have_poll = true;
        generation = timeline_generation;
        local_source = timeline_local_source;
    }

    const double current_time = c_time_pos.load(std::memory_order_relaxed);
    double duration = c_duration.load(std::memory_order_relaxed);
    std::vector<BufferedRange> ranges;
    std::vector<ChapterMarker> chapters;
    {
        std::lock_guard<std::mutex> lock(prop_mutex);
        double probed_duration = 0.0;
        if (mpv_get_property(mpv.get(), "duration", MPV_FORMAT_DOUBLE, &probed_duration) >= 0 &&
            std::isfinite(probed_duration) && probed_duration > 0.0)
            duration = probed_duration;

        mpv_node cache_node{};
        double cache_duration = 0.0;
        if (mpv_get_property(mpv.get(), "demuxer-cache-state", MPV_FORMAT_NODE,
                             &cache_node) >= 0 &&
            valid_duration(duration))
            ranges = parse_buffered_ranges(cache_node, duration, current_time,
                                           cache_duration);
        mpv_free_node_contents(&cache_node);
        if (ranges.empty() && valid_duration(duration) && !local_source)
        {
            double props_cache_duration = 0.0;
            if (mpv_get_property(mpv.get(), "demuxer-cache-duration", MPV_FORMAT_DOUBLE,
                                 &props_cache_duration) >= 0 &&
                std::isfinite(props_cache_duration) && props_cache_duration > 0.0)
                cache_duration = props_cache_duration;
            if (cache_duration > 0.0 && std::isfinite(current_time) && current_time >= 0.0)
            {
                const double start = std::clamp(current_time, 0.0, duration);
                const double end = std::clamp(current_time + cache_duration, 0.0, duration);
                if (end > start + 0.001)
                    ranges.push_back({start, end});
            }
        }

        mpv_node chapter_node{};
        if (mpv_get_property(mpv.get(), "chapter-list", MPV_FORMAT_NODE,
                             &chapter_node) >= 0)
            chapters = parse_chapters(chapter_node, duration);
        mpv_free_node_contents(&chapter_node);
    }

    if (!valid_duration(duration))
    {
        duration = 0.0;
        ranges.clear();
        chapters.clear();
    }
    else
    {
        // Drop/clamp stale ranges from a previous file or live/NaN values.
        ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                    [duration](const BufferedRange &r) {
                                        return !std::isfinite(r.start) ||
                                               !std::isfinite(r.end) ||
                                               r.end <= r.start || r.start >= duration;
                                    }),
                     ranges.end());
        for (BufferedRange &r : ranges)
        {
            r.start = std::clamp(r.start, 0.0, duration);
            r.end = std::clamp(r.end, 0.0, duration);
        }
        if (local_source || ranges_cover_track(ranges, duration))
            ranges.clear();
    }

    std::lock_guard<std::mutex> lock(timeline_mutex);
    if (generation != timeline_generation)
        return;
    timeline_state.buffered_ranges = std::move(ranges);
    timeline_state.chapters = std::move(chapters);
    timeline_state.duration = duration;
    timeline_waiting_load = false;
}

double MpvPlayer::get_property_double(const std::string &name) const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    double val = 0;
    mpv_get_property(mpv.get(), name.c_str(), MPV_FORMAT_DOUBLE, &val);
    return val;
}

std::string MpvPlayer::get_property_string(const std::string &name) const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    char *value = nullptr;
    if (mpv_get_property(mpv.get(), name.c_str(), MPV_FORMAT_STRING, &value) < 0)
        return std::string();
    std::string out = value ? value : "";
    if (value)
        mpv_free(value);
    return out;
}

bool MpvPlayer::set_property(const std::string &name, const std::string &value)
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    const int rc = mpv_set_property_string(mpv.get(), name.c_str(), value.c_str());
    if (rc < 0)
        std::fprintf(stderr, "[mpv] set %s failed: %s\n", name.c_str(),
                     mpv_error_string(rc));
    return rc >= 0;
}

void MpvPlayer::seek(double position)
{
    if (std::isfinite(position))
        last_seek_target.store(std::max(0.0, position));
    seek_gen.fetch_add(1);
    // mpv only keeps --stream-record contiguous when the seek stays inside
    // the demuxer cache (it re-reads cached bytes there); a seek beyond it
    // makes the stream layer skip data and leaves a hole in the recording.
    if (!is_position_cached(position))
        seeked = true;
    std::string pos_str = std::to_string(position);
    // exact: without it a video stream seeks to the previous keyframe, which
    // can land up to a couple of seconds early (audible as a skip backwards
    // at the audio->video hand-over, and wrong after a user seek). Audio-only
    // streams are unaffected; exact is simply more precise.
    const char *cmd[] = {"seek", pos_str.c_str(), "absolute+exact", nullptr};
    mpv_command_async(mpv.get(), 0, cmd);
}

// True when `pos` is covered by one of the demuxer cache's seekable ranges.
bool MpvPlayer::is_position_cached(double pos) const
{
    std::lock_guard<std::mutex> lock(prop_mutex);
    mpv_node node;
    if (mpv_get_property(mpv.get(), "demuxer-cache-state", MPV_FORMAT_NODE, &node) < 0)
        return false;
    bool cached = false;
    if (node.format == MPV_FORMAT_NODE_MAP && node.u.list)
    {
        auto as_double = [](const mpv_node &v) -> double
        {
            if (v.format == MPV_FORMAT_DOUBLE)
                return v.u.double_;
            if (v.format == MPV_FORMAT_INT64)
                return (double)v.u.int64;
            return -1.0;
        };
        for (int i = 0; i < node.u.list->num && !cached; ++i)
        {
            const char *key = node.u.list->keys[i];
            const mpv_node &val = node.u.list->values[i];
            if (!key || strcmp(key, "seekable-ranges") != 0)
                continue;
            if (val.format != MPV_FORMAT_NODE_ARRAY || !val.u.list)
                continue;
            for (int j = 0; j < val.u.list->num && !cached; ++j)
            {
                const mpv_node &range = val.u.list->values[j];
                if (range.format != MPV_FORMAT_NODE_MAP || !range.u.list)
                    continue;
                double start = -1.0, end = -1.0;
                for (int k = 0; k < range.u.list->num; ++k)
                {
                    const char *rkey = range.u.list->keys[k];
                    if (!rkey)
                        continue;
                    if (strcmp(rkey, "start") == 0)
                        start = as_double(range.u.list->values[k]);
                    else if (strcmp(rkey, "end") == 0)
                        end = as_double(range.u.list->values[k]);
                }
                if (start >= 0.0 && end >= start && pos >= start && pos <= end)
                    cached = true;
            }
        }
    }
    mpv_free_node_contents(&node);
    return cached;
}

bool MpvPlayer::set_stream_record(const std::string &path)
{
    return set_property("stream-record", path);
}

bool MpvPlayer::set_volume(double vol)
{
    // Fractional volumes matter during a fade: at the quiet start of the
    // perceptual ramp integer percent steps would be silent for a while and
    // then jump.
    char buf[32];
    snprintf(buf, sizeof(buf), "%.4f", vol);
    return set_property("volume", buf);
}

double probe_audio_file_duration(const std::string &path)
{
    mpv_handle *h = mpv_create();
    if (!h)
        return -1.0;
    mpv_set_option_string(h, "video", "no");
    mpv_set_option_string(h, "ao", "null"); // no sound, but the file still demuxes
    mpv_set_option_string(h, "terminal", "no");
    mpv_set_option_string(h, "msg-level", "all=no");
    if (mpv_initialize(h) < 0)
    {
        mpv_destroy(h);
        return -1.0;
    }
    // Frozen right after load: we only want the header's duration, so the
    // probe must not play (or race to EOF on short files).
    mpv_set_property_string(h, "pause", "yes");
    const char *cmd[] = {"loadfile", path.c_str(), "replace", nullptr};
    if (mpv_command_async(h, 0, cmd) < 0)
    {
        mpv_terminate_destroy(h);
        return -1.0;
    }
    double dur = -1.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(tunable_int("playback.mpv_ready_ms"));
    while (dur < 0.0 && std::chrono::steady_clock::now() < deadline)
    {
        mpv_event *ev = mpv_wait_event(h, 0.1);
        if (ev->event_id == MPV_EVENT_SHUTDOWN || ev->event_id == MPV_EVENT_END_FILE)
            break; // load error / unreadable file
        double d = 0.0;
        if (mpv_get_property(h, "duration", MPV_FORMAT_DOUBLE, &d) >= 0 && d > 0.0)
            dur = d;
    }
    mpv_terminate_destroy(h);
    return dur;
}

bool probe_local_audio_metadata(const std::string &path, LocalAudioMeta &out)
{
    out = LocalAudioMeta{};
    mpv_handle *h = mpv_create();
    if (!h)
        return false;
    mpv_set_option_string(h, "video", "no");
    mpv_set_option_string(h, "ao", "null");
    mpv_set_option_string(h, "terminal", "no");
    mpv_set_option_string(h, "msg-level", "all=no");
    if (mpv_initialize(h) < 0)
    {
        mpv_destroy(h);
        return false;
    }
    // Load, never play: we only want the header's tags and duration.
    mpv_set_property_string(h, "pause", "yes");
    const char *cmd[] = {"loadfile", path.c_str(), "replace", nullptr};
    if (mpv_command_async(h, 0, cmd) < 0)
    {
        mpv_terminate_destroy(h);
        return false;
    }

    double dur = -1.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(tunable_int("playback.mpv_seek_ms"));
    while (dur < 0.0 && std::chrono::steady_clock::now() < deadline)
    {
        mpv_event *ev = mpv_wait_event(h, 0.05);
        if (ev->event_id == MPV_EVENT_SHUTDOWN)
            break;
        double d = 0.0;
        if (mpv_get_property(h, "duration", MPV_FORMAT_DOUBLE, &d) >= 0 && d > 0.0)
            dur = d;
        if (ev->event_id == MPV_EVENT_END_FILE)
            break; // load error / unreadable file
    }
    if (dur <= 0.0)
    {
        mpv_terminate_destroy(h);
        return false;
    }

    auto tag = [&](const char *key) -> std::string {
        char *v = mpv_get_property_string(h, key);
        std::string s = v ? v : "";
        if (v)
            mpv_free(v);
        return s;
    };
    out.title = tag("metadata/by-key/title");
    if (out.title.empty())
        out.title = tag("metadata/by-key/Title");
    out.artist = tag("metadata/by-key/artist");
    if (out.artist.empty())
        out.artist = tag("metadata/by-key/Artist");
    out.album = tag("metadata/by-key/album");
    if (out.album.empty())
        out.album = tag("metadata/by-key/Album");
    out.duration = dur;
    out.readable = true;
    mpv_terminate_destroy(h);
    return true;
}