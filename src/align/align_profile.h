#pragma once

// Lightweight per-stage wall-clock profiler shared by crossfade-align and the
// Auto-Sync/AutoMix worker status surfaces. Thread-safe global counters.

#include <chrono>
#include <cstdio>
#include <string>

namespace align
{

void profile_reset();
void profile_add(const std::string &stage, double seconds);
void profile_count(const std::string &stage, int delta = 1);
double profile_sec(const std::string &stage);
int profile_calls(const std::string &stage);
std::string profile_summary();
void profile_log(const char *prefix = "timing");

class ProfileScope
{
public:
    explicit ProfileScope(const char *stage)
        : stage_(stage ? stage : ""), t0_(std::chrono::steady_clock::now())
    {
    }
    ~ProfileScope()
    {
        if (!stage_.empty())
            profile_add(stage_, std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() - t0_)
                                    .count());
    }
    ProfileScope(const ProfileScope &) = delete;
    ProfileScope &operator=(const ProfileScope &) = delete;

private:
    std::string stage_;
    std::chrono::steady_clock::time_point t0_;
};

} // namespace align
