#pragma once

#include <string>
#include <vector>

// Cached playback timeline metadata shared with the seek bars (updated from
// mpv events/throttled polling, never queried per frame).
struct BufferedRange
{
    double start = 0.0;
    double end = 0.0;
};

struct ChapterMarker
{
    double time = 0.0;
    std::string title;
};

struct PlaybackTimeline
{
    std::vector<BufferedRange> buffered_ranges;
    std::vector<ChapterMarker> chapters;
    double duration = 0.0;
};

// YouTube chapter metadata fetched off-thread for the current track.
struct PlaybackChapters
{
    std::string track_id;
    std::vector<ChapterMarker> chapters;
};
