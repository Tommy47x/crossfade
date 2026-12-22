#pragma once
#include <mpv/client.h>
#include <memory>
#include <string>
#include <functional>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>
#include "types.h"

class MpvPlayer
{
public:
    using EventCallback = std::function<void(const std::string &event_type)>;

    MpvPlayer(const std::string &browser, const std::string &ao = std::string());
    ~MpvPlayer();

    // `ao` overrides mpv's audio output (empty = system default; "null" is
    // used by the headless dual-player self-tests).
    bool play(const std::string &url);      // replaces playlist with this track
    // Start a local/remote file at an explicit cue position (used by AutoMix
    // trimmed intro cueing).
    bool play_at(const std::string &url, double start_sec);
    // Load a video stream (the render surface draws it).
    bool play_video(const std::string &url);
    // Decode video from the current stream, or stop decoding it. The render
    // surface stays attached; toggling only changes the track selection.
    void set_video_enabled(bool enabled);
    // Select/disable the audio track. Video playback mutes it: the sound
    // keeps coming from the player that owns audio playback.
    void set_audio_enabled(bool enabled);
    // True when the current file has a decodable video track.
    bool has_video() const;
    // Number of demuxed tracks. 0 while a ytdl resolve is still in flight
    // (START_FILE fires before the hook has opened the real file).
    int track_count() const;
    // True while the player has stalled to fill its cache.
    bool is_buffering() const;
    bool is_paused() const;
    bool is_seeking() const;
    bool is_core_idle() const;
    void stop();
    void toggle_pause();
    bool set_paused(bool paused);
    bool is_playing() const;
    void set_event_callback(EventCallback cb);
    void process_events();

    // Record the current stream to a file (empty string stops recording).
    // Used to save streamed audio into the offline cache without a second
    // download.
    bool set_stream_record(const std::string &path);
    // Crossfade length in seconds for playlist transitions (0 disables).
    bool set_crossfade(double seconds);
    // True if a seek landed outside the demuxer cache since the current
    // file was loaded: mpv then skips stream data, which punches a hole in
    // an active --stream-record, so callers discard that recording.
    bool was_seeked() const { return seeked; }
    // True when `pos` lies inside a cached, seekable region. Seeking there
    // re-reads from the cache, so the recorder keeps a contiguous file.
    bool is_position_cached(double pos) const;
    // Bumped on every seek(); lets callers detect that someone else seeked
    // (e.g. a user scrub invalidates a deferred session-restore seek).
    std::uint64_t seek_generation() const { return seek_gen.load(); }
    // Requested target of the latest seek() (-1 before the first seek). Lets
    // lyric highlight reset immediately to the exact new position instead of
    // trusting mpv's cached pre-seek time-pos for a frame.
    double seek_target() const { return last_seek_target.load(); }
    // Incremented whenever the loaded media timeline changes (file load /
    // replay / loop restart / end). The lyrics clock uses it as an explicit
    // track-restart epoch so repeat-one never lets the visual clock stall.
    std::uint64_t load_generation() const;

    // ---- const added so it can be called from const contexts ----
    double get_property_double(const std::string &name) const;
    std::string get_property_string(const std::string &name) const;

    // Cached mirrors of time-pos / duration / volume, kept fresh by property
    // observers drained in process_events(). Hot per-frame readers (seek
    // bar, MPRIS position, crossfade window check) use these instead of a
    // synchronous mpv API round-trip each frame. -1 = unknown/not playing.
    double cached_time_pos() const { return c_time_pos.load(std::memory_order_relaxed); }
    double cached_duration() const { return c_duration.load(std::memory_order_relaxed); }
    double cached_volume() const { return c_volume.load(std::memory_order_relaxed); }
    // Copy of the cached buffered ranges and chapter markers. Cheap (small
    // vectors) and safe to call from the UI thread.
    PlaybackTimeline playback_timeline() const;
    bool set_property(const std::string &name, const std::string &value);
    void seek(double position);
    bool set_volume(double vol);
    // Mute without touching the user's stored volume (used by --mute runs).
    void set_muted(bool muted);
    // Playback rate (1.0 = normal). Set on both instances so it survives the
    // crossfade role swap.
    bool set_speed(double speed);
    // Pitch correction for non-1.0 playback speeds (mpv's
    // audio-pitch-correction). Off lets speed changes shift pitch naturally.
    bool set_pitch_correction(bool enabled);
    // Raw audio filter chain (mpv `af` property); "" clears it.
    bool set_af(const std::string &af);

    mpv_handle *handle() const { return mpv.get(); }

private:
    bool load_file(const std::string &url, bool video);
    void reset_timeline(bool local_source, bool waiting_for_load);
    void poll_timeline(bool force);
    struct Deleter
    {
        void operator()(mpv_handle *h)
        {
            if (h)
                mpv_destroy(h);
        }
    };
    std::unique_ptr<mpv_handle, Deleter> mpv;
    std::atomic<bool> playing{false};
    std::atomic<double> c_time_pos{-1.0};
    std::atomic<double> c_duration{-1.0};
    std::atomic<double> c_volume{-1.0};
    std::atomic<bool> seeked{false};
    std::atomic<std::uint64_t> seek_gen{0};
    std::atomic<double> last_seek_target{-1.0};
    // Audio track selection for the next file (false = muted video player).
    std::atomic<bool> audio_enabled{true};
    // Set by play(): mpv ends the file we're replacing with reason STOP, which
    // is our track change rather than a real "stop playback" event.
    std::atomic<bool> replacing{false};
    EventCallback event_cb;
    // Recursive: the main event handler re-binds callbacks when the two
    // players swap roles at the end of a crossfade, while process_events()
    // still holds the lock it took to dispatch into that handler.
    std::recursive_mutex cb_mutex;
    mutable std::mutex prop_mutex; // mutable so const method can lock it

    mutable std::mutex timeline_mutex;
    PlaybackTimeline timeline_state;
    bool timeline_local_source = false;
    bool timeline_waiting_load = false;
    bool timeline_have_poll = false;
    std::chrono::steady_clock::time_point timeline_last_poll{};
    std::uint64_t timeline_generation = 0;
};

// Probe the duration of a local audio file with a throwaway libmpv instance
// (no audio/video output, never advances past the header). Returns -1 when
// the file can't be opened or has no readable duration. Used to validate a
// finished --stream-record before it's moved into the cache.
double probe_audio_file_duration(const std::string &path);

// Metadata for a local audio file, read with a throwaway libmpv instance.
// Used when the user adds songs from disk. `readable` is true when the file
// opened and reported a positive duration; title/artist/album are the file's
// tags (empty when absent).
struct LocalAudioMeta
{
    bool readable = false;
    double duration = -1.0;
    std::string title;
    std::string artist;
    std::string album;
};

bool probe_local_audio_metadata(const std::string &path, LocalAudioMeta &out);