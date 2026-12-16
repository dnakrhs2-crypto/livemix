#pragma once
#include "CollabProtocol.h"
#include "lm_asrc.h"
#include <atomic>
#include <functional>
#include <vector>

namespace gocue::livemix::collab
{
class CollabSender
{
public:
    using Sink = std::function<void (const Header&, const uint8_t*)>;
    using PairedSink = std::function<void (const Header&, const uint8_t*, const contracts::RawAudioView&)>;
    struct RawInput
    {
        uint64_t ticket;
        const float* left;
        const float* right;
    };
    CollabSender();
    ~CollabSender();
    // Lifecycle thread, with producer and consumer excluded by CollabAudio.
    void prepare (double deviceRate, int maxBlock, uint32_t wireRate = defaultWireRate);
    void resetSession() noexcept;
    // Snapshot before capturing the block. A later subscription cannot claim it.
    uint64_t rawTicket() const noexcept { return captureTicket.load (std::memory_order_acquire); }
    void push (const float* left, const float* right, int frames, RawInput = {}) noexcept; // audio producer
    void setRawRequests (const contracts::RawKeys&) noexcept; // consumer only, between drains
    void drain (const Sink&); // one sender thread (or an offline test)
    void drainPaired (const PairedSink&);
    void* getEvent() const noexcept { return event; }
    uint64_t getNextFrame() const noexcept { return publishedFrame.load(); }
    uint64_t getOverruns() const noexcept { return overruns.load(); }

private:
    void* event = nullptr;
    std::vector<float> fifo;
    std::vector<double> asrcStorage;
    lm_asrc* asrc = nullptr;
    uint64_t capacity = 0, nextFrame = 0;
    std::atomic<uint64_t> read { 0 }, write { 0 }, publishedFrame { 0 }, overruns { 0 };
    std::array<float, framesPerPacket * channels> converted {};
    std::array<float, framesPerPacket> packetL {}, packetR {};
    int packetFill = 0;

    struct Subscriber
    {
        contracts::RawKey key;
        uint64_t since = 0;
        int warmup = 0;
        bool complete = false;
    };
    std::array<Subscriber, contracts::remoteSlots> subscribers {};
    std::atomic<uint64_t> captureTicket { 0 };
    uint64_t ticketCounter = 0, rawStart = 0, lastInputTicket = 0;
    std::vector<uint64_t> tickets;
    std::vector<float> rawFifo;
    std::vector<double> rawStorage;
    lm_asrc* rawAsrc = nullptr;
    int historyFrames = 0;
    bool rawAligned = false;
    std::array<float, framesPerPacket * channels> rawConverted {};
    std::array<float, framesPerPacket> rawL {}, rawR {};
};
}
