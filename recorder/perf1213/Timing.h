#pragma once
#include <chrono>
#include <array>

namespace timing
{
using Clock = std::chrono::steady_clock;
inline double elapsed(Clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(Clock::now()-t).count();
}
enum Phase { validate, delta, equality, plan, links, tidy, wave, scan, wav, derived, gpuMap, headerOpen, headerCheck, count };
struct Counters
{
    std::array<double, count> times{};
    std::array<int, count> calls{};
};
inline thread_local Counters counters;
// Read by the synthetic output on its own callback thread.
inline thread_local int unpreparedFrames = -1;
inline void finish(Phase phase,Clock::time_point start)
{
    counters.times[phase]+=elapsed(start);
    ++counters.calls[phase];
}
struct Scope
{
    Phase phase;
    Clock::time_point start = Clock::now();
    ~Scope()
    {
        finish(phase,start);
    }
};
}
