#include "sync_queue.h"

#include <algorithm>

namespace syncsched
{

std::string Queue::key_for(const std::string &track_id, const std::string &cache_key)
{
    return track_id + "\n" + cache_key;
}

bool Queue::add(const QueueItem &item, double now)
{
    if (item.track_id.empty() || item.cache_key.empty())
        return false;
    const std::string key = key_for(item.track_id, item.cache_key);
    if (std::find(active_.begin(), active_.end(), key) != active_.end())
        return false;
    for (QueueItem &existing : items_)
    {
        if (key_for(existing.track_id, existing.cache_key) != key)
            continue;
        const int old_pri = (int)existing.tier;
        const int new_pri = (int)item.tier;
        if (new_pri >= old_pri)
            return false; // duplicate at same/lower priority
        existing.tier = item.tier;
        if (item.tier == Tier::NowPlaying)
        {
            existing.enqueued_at = now;
            existing.order = next_order_++;
        }
        return true;
    }
    QueueItem copy = item;
    if (copy.order == 0)
        copy.order = next_order_++;
    if (copy.tier == Tier::NowPlaying && copy.enqueued_at <= 0.0)
        copy.enqueued_at = now;
    items_.push_back(std::move(copy));
    return true;
}

void Queue::remove_track(const std::string &track_id)
{
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const QueueItem &i) { return i.track_id == track_id; }),
                 items_.end());
    active_.erase(std::remove_if(active_.begin(), active_.end(),
                                 [&](const std::string &k) {
                                     return k.size() > track_id.size() &&
                                            k.compare(0, track_id.size() + 1,
                                                      track_id + "\n") == 0;
                                 }),
                  active_.end());
}

void Queue::remove_key(const std::string &track_id, const std::string &cache_key)
{
    const std::string key = key_for(track_id, cache_key);
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const QueueItem &i) {
                                    return key_for(i.track_id, i.cache_key) == key;
                                }),
                 items_.end());
    active_.erase(std::remove(active_.begin(), active_.end(), key), active_.end());
}

void Queue::clear()
{
    items_.clear();
    active_.clear();
}

void Queue::remove_pending_track(const std::string &track_id)
{
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const QueueItem &i) { return i.track_id == track_id; }),
                 items_.end());
}

bool Queue::contains(const std::string &track_id, const std::string &cache_key) const
{
    const std::string key = key_for(track_id, cache_key);
    if (std::find(active_.begin(), active_.end(), key) != active_.end())
        return true;
    for (const QueueItem &i : items_)
        if (key_for(i.track_id, i.cache_key) == key)
            return true;
    return false;
}

void Queue::mark_active(const std::string &track_id, const std::string &cache_key)
{
    const std::string key = key_for(track_id, cache_key);
    remove_key(track_id, cache_key);
    if (std::find(active_.begin(), active_.end(), key) == active_.end())
        active_.push_back(key);
}

void Queue::clear_active(const std::string &track_id, const std::string &cache_key)
{
    const std::string key = key_for(track_id, cache_key);
    active_.erase(std::remove(active_.begin(), active_.end(), key), active_.end());
}

bool Queue::has_tier(Tier tier) const
{
    for (const QueueItem &i : items_)
        if (i.tier == tier)
            return true;
    return false;
}

namespace
{
bool better(const QueueItem &a, const QueueItem &b)
{
    if ((int)a.tier != (int)b.tier)
        return (int)a.tier < (int)b.tier;
    if (a.tier == Tier::Backfill)
        return a.order < b.order;
    if (a.enqueued_at != b.enqueued_at)
        return a.enqueued_at < b.enqueued_at;
    return a.order < b.order;
}
} // namespace

bool Queue::peek_ready(double now, double dwell_sec, QueueItem &out) const
{
    // Tier 1 dwell gate: hold all work while a fresh now-playing entry is
    // still inside its dwell window.
    const QueueItem *best = nullptr;
    for (const QueueItem &i : items_)
    {
        if (i.tier == Tier::NowPlaying)
        {
            if (now - i.enqueued_at < dwell_sec)
                return false;
            if (!best || better(i, *best))
                best = &i;
        }
    }
    if (best)
    {
        out = *best;
        return true;
    }
    for (const QueueItem &i : items_)
        if (!best || better(i, *best))
            best = &i;
    if (!best)
        return false;
    out = *best;
    return true;
}

bool Queue::pop_ready(double now, double dwell_sec, QueueItem &out)
{
    if (!peek_ready(now, dwell_sec, out))
        return false;
    const std::string key = key_for(out.track_id, out.cache_key);
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const QueueItem &i) {
                                    return key_for(i.track_id, i.cache_key) == key;
                                }),
                 items_.end());
    return true;
}

std::vector<QueueItem> Queue::snapshot() const
{
    std::vector<QueueItem> out = items_;
    std::sort(out.begin(), out.end(), better);
    return out;
}

} // namespace syncsched
