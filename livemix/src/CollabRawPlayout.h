#pragma once
#include "CollabProtocol.h"
#include "CollabPlc.h"
#include <atomic>
#include <memory>

namespace gocue::livemix::collab
{
enum class RawPlayback { inactive, buffering, receiving, recovering };
struct RawPlaybackStats
{
    RawPlayback playback = RawPlayback::inactive;
    uint64_t realFrames = 0, missingFrames = 0, concealedFrames = 0, silentFrames = 0;
    uint64_t missingPackets = 0, latePackets = 0, epochChanges = 0;
    double lossPercent = 0, longestGapMs = 0;
};

// One Studio request in one source epoch. The control thread owns its lifetime
// through CollabAudio's immutable roster. No independent cursor, PI or ASRC.
class CollabRawPlayout
{
public:
    CollabRawPlayout (uint32_t origin, uint32_t epoch, bool web, uint64_t studioHandle,
                      const CollabRawPlayout* previousEpoch = nullptr);
    void prepare (double deviceRate, int maxBlock);
    const uint32_t origin, epoch;
    const bool web;
    const uint64_t handle;

    // Transport worker. A web request is local, with its handle as generation.
    void approve (uint64_t requestId) noexcept;
    bool push (const contracts::HeaderV2&, const uint8_t* pcm, uint64_t requestId) noexcept;
    RawPlaybackStats stats() const noexcept;
    float readPeak() noexcept { return peak.exchange (0.0f); }

private:
    friend class CollabPlayout;
    using Packet = std::array<float, framesPerPacket * channels>;
    struct Slot
    {
        std::atomic<unsigned> state { 0 }; // empty / owned / ready
        uint64_t frame = 0, request = 0;
        uint32_t epoch = 0;
        Packet pcm {};
    };
    struct Totals
    {
        std::atomic<uint64_t> real { 0 }, concealed { 0 }, silence { 0 }, missingPackets { 0 }, late { 0 };
        std::atomic<double> longestMs { 0 };
    };
    std::shared_ptr<Totals> totals; // only counters survive an epoch boundary
    const uint64_t epochChanges;
    std::unique_ptr<Slot[]> slots;
    std::atomic<uint64_t> approved { 0 }, ready { 0 }, cursor { 0 };
    std::atomic<float> peak { 0 };

    // Audio thread. All positions and frame counts come from CollabPlayout.
    void begin (uint64_t request, int frames) noexcept;
    void refill (bool loss, bool discard) noexcept;
    void load (uint64_t frame, int skip) noexcept;
    void render (int offset, int count) noexcept;
    void finishChunk (float* left, float* right, int made, int n, bool loss) noexcept;
    contracts::PartnerRawBlock finish (float* left, float* right, bool playing) noexcept;
    void missing (float* dst, int count, bool conceal) noexcept;

    CollabPlc plc;
    Packet packet {};
    std::array<float, 2> lastInput {}, lastOutput {}, releaseTail {};
    std::vector<float> output;
    contracts::PartnerRawBlock block;
    uint64_t current = 0, gap = 0;
    double rate = 0;
    int fadeIn = 0, release = 0, releaseFrames = 1;
    int goodFrames = 0, goodBlocks = 0, waitingFrames = 0;
    bool real = false, haveHistory = false, started = false, delivered = false, recovering = false;
};
}
