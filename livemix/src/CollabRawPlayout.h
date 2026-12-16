#pragma once
#include "CollabPlayout.h"
#include <cmath>

namespace gocue::livemix::collab
{
enum class RawPlayback { inactive, buffering, receiving, recovering };
struct RawPlaybackStats
{
    RawPlayback playback = RawPlayback::inactive;
    uint64_t realFrames = 0, missingFrames = 0, concealedFrames = 0, silentFrames = 0;
    uint64_t missingPackets = 0, latePackets = 0, epochChanges = 0, cursor = 0;
    double lossPercent = 0, longestGapMs = 0, alignmentMs = 0, trackingPpm = 0;
};

// One clock decision per device block. Delay the decision along with the PCM:
// the writer can finish exactly the same timeline even if callbacks stop,
// the origin leaves or the next epoch is already playing.
struct RawSpan
{
    double first = 0, ppm = 0;
    int frames = 0;
    bool realign = false;
    unsigned segment = 0;
};
struct RawPackets;
struct RawPlan
{
    std::shared_ptr<RawPackets> packets;
    uint64_t request = 0;
    uint32_t wire = 0;
    RawSpan span;
    std::array<float, 2> levels {};
    static int delay (double rate) noexcept { return (int) std::lround (rate); }
};

// Independent instances for the delayed playout and a take. Neither can
// consume or evict the other's packets. All allocations are in prepare().
class RawReader
{
public:
    void prepare (double rate, int maxBlock, uint32_t wire);
    static uint64_t nowMs() noexcept;
    struct Result { int concealed = 0, silent = 0, missingPackets = 0; uint64_t longest = 0; };
    Result render (const RawPackets&, uint64_t request, const RawSpan&, float* left, float* right,
                   bool publishCursor, uint64_t deadlineMs = 0) noexcept;
    void reset() noexcept { initialized = false; tail = {}; }
private:
    void prime (const RawPackets&, uint64_t, double, uint64_t stop, uint64_t deadline) noexcept;
    std::vector<double> storage;
    lm_asrc* asrc = nullptr;
    CollabPlc plc;
    std::vector<float> output;
    std::array<float, framesPerPacket * channels> packet {};
    std::array<float, 2> tail {};
    uint64_t next = 0, gap = 0;
    double ratio = 1;
    unsigned segment = 0;
    int position = framesPerPacket, fade = 0, fadeFrames = 1;
    bool initialized = false, real = false, history = false;
};

class CollabRawPlayout
{
public:
    CollabRawPlayout (uint32_t origin, uint32_t epoch, bool web, uint64_t studioHandle,
                      const CollabRawPlayout* previousEpoch = nullptr);
    void prepare (double deviceRate, int maxBlock, uint32_t wire = defaultWireRate);
    const uint32_t origin, epoch;
    const bool web;
    const uint64_t handle;

    void approve (uint64_t requestId) noexcept;
    bool push (const contracts::HeaderV2&, const uint8_t* pcm, uint64_t requestId) noexcept;
    RawPlaybackStats stats() const noexcept;
    float readPeak() noexcept { return peak.exchange (0.0f); }

    contracts::PartnerRawBlock pull (CollabPlayout::Clock, float* left, float* right, int frames) noexcept;
    const RawPlan& recordingPlan() const noexcept { return plan; }

private:
    struct Totals
    {
        std::atomic<uint64_t> real { 0 }, concealed { 0 }, silence { 0 }, missingPackets { 0 }, late { 0 };
        std::atomic<double> longestMs { 0 };
    };
    std::shared_ptr<Totals> totals;
    const uint64_t epochChanges;
    std::atomic<uint64_t> approved { 0 }, ready { 0 };
    std::atomic<float> peak { 0 };
    std::array<std::atomic<float>, 2> receivedPeaks {};
    std::atomic<double> errorMs { 0 }, tracking { 0 };

    RawPlan plan;
    RawReader reader;
    std::vector<RawSpan> spans;
    size_t head = 0, tail = 0;
    double rate = 0, ratio = 0, first = 0;
    int buffered = 0, goodFrames = 0, goodBlocks = 0;
    bool started = false;
    unsigned segment = 0;
};
}
