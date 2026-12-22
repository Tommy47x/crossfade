#include "align_profile.h"

#include <cstdio>
#include <map>
#include <mutex>
#include <vector>

namespace align
{
namespace
{
struct Entry
{
    double seconds = 0.0;
    int calls = 0;
};

std::mutex g_mutex;
std::map<std::string, Entry> g_entries;
std::vector<std::string> g_order;

void touch_locked(const std::string &stage)
{
    if (g_entries.find(stage) == g_entries.end())
        g_order.push_back(stage);
    g_entries[stage];
}
} // namespace

void profile_reset()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_entries.clear();
    g_order.clear();
}

void profile_add(const std::string &stage, double seconds)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    touch_locked(stage);
    g_entries[stage].seconds += seconds;
}

void profile_count(const std::string &stage, int delta)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    touch_locked(stage);
    g_entries[stage].calls += delta;
}

double profile_sec(const std::string &stage)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_entries.find(stage);
    return it == g_entries.end() ? 0.0 : it->second.seconds;
}

int profile_calls(const std::string &stage)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_entries.find(stage);
    return it == g_entries.end() ? 0 : it->second.calls;
}

std::string profile_summary()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string out;
    for (const std::string &stage : g_order)
    {
        const Entry &e = g_entries[stage];
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s=%.3fs%s", stage.c_str(), e.seconds,
                      e.calls > 0 ? ("(" + std::to_string(e.calls) + ")").c_str()
                                  : "");
        if (!out.empty())
            out += ' ';
        out += buf;
    }
    return out;
}

void profile_log(const char *prefix)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_order.empty())
        return;
    std::fprintf(stderr, "[%s]", prefix ? prefix : "timing");
    for (const std::string &stage : g_order)
    {
        const Entry &e = g_entries[stage];
        std::fprintf(stderr, " %s=%.3fs", stage.c_str(), e.seconds);
        if (e.calls > 0)
            std::fprintf(stderr, "(%d)", e.calls);
    }
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

} // namespace align
