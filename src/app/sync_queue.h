#pragma once

// Pure 3-tier automatic background sync scheduler.
//
// Tier 1 = currently playing (after a short dwell timer so rapid skips do not
// launch work). Tier 2 = 1-2 upcoming queue tracks. Tier 3 = idle library
// backfill. One job runs at a time; entries are deduplicated by
// (track_id, cache_key), including the currently in-flight job.

#include <cstdint>
#include <string>
#include <vector>

namespace syncsched
{

enum class Tier
{
    NowPlaying = 1,
    UpNext = 2,
    Backfill = 3,
};

struct QueueItem
{
    std::string track_id;
    std::string cache_key;
    Tier tier = Tier::Backfill;
    double enqueued_at = 0.0;
    uint64_t order = 0;
};

class Queue
{
public:
    static std::string key_for(const std::string &track_id, const std::string &cache_key);

    // Returns false when the same (track_id, cache_key) is already queued or
    // in flight. If it is queued at a lower tier, promotes it in place (and
    // refreshes the dwell timestamp when promoting to Tier 1).
    bool add(const QueueItem &item, double now);

    // Remove queued entries (e.g. stale tier-1 item after the user skips, or
    // an explicit Re-sync replaces a queued entry).
    void remove_track(const std::string &track_id);
    void remove_key(const std::string &track_id, const std::string &cache_key);
    void clear();

    void remove_pending_track(const std::string &track_id);
    bool contains(const std::string &track_id, const std::string &cache_key) const;
    void mark_active(const std::string &track_id, const std::string &cache_key);
    void clear_active(const std::string &track_id, const std::string &cache_key);

    bool empty() const { return items_.empty(); }
    size_t size() const { return items_.size(); }
    bool has_tier(Tier tier) const;

    // Ready item selection. A pending Tier 1 item blocks lower tiers until its
    // dwell timer elapses.
    bool peek_ready(double now, double dwell_sec, QueueItem &out) const;
    bool pop_ready(double now, double dwell_sec, QueueItem &out);

    std::vector<QueueItem> snapshot() const;

private:
    std::vector<QueueItem> items_;
    std::vector<std::string> active_;
    uint64_t next_order_ = 1;
};

} // namespace syncsched
