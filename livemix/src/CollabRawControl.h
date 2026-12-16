#pragma once
#include "CollabRoster.h"
#include <atomic>
#include <bitset>
#include <functional>

namespace gocue::livemix::collab
{
enum class RawStatus { left, checking, available, legacy, hostLegacy, web, requesting, approved, rejected, noResponse, stopped };
struct RawPeerState
{
    contracts::ParticipantId participantId = 0;
    contracts::StreamEpoch sourceEpoch = 0;
    RawStatus support = RawStatus::left, status = RawStatus::left;
    contracts::RawReason reason = contracts::RawReason::none;
    uint64_t handle = 0, requestId = 0; // stable Studio handle, current wire id
    bool operator== (const RawPeerState& p) const noexcept
    {
        return participantId == p.participantId && sourceEpoch == p.sourceEpoch && support == p.support
            && status == p.status && reason == p.reason && handle == p.handle && requestId == p.requestId;
    }
};

// One owner (the star worker). All times are injected monotonic milliseconds.
// The only cross-thread operation is reserving a Studio request number.
class CollabRawControl
{
public:
    using Send = std::function<void (uint32_t link, const contracts::RawControl&)>;
    explicit CollabRawControl (Send, uint8_t features = contracts::rawFeatures);
    void install (const RosterSnapshot&, uint32_t self);
    void acknowledge (uint32_t peer, uint32_t generation);
    void disconnect (uint32_t peer);
    void close();
    uint64_t issueId() noexcept { return ++lastIssued; }
    void request (uint32_t source, uint64_t handle, uint64_t now);
    void stop (uint32_t source, uint64_t handle, uint64_t now);
    void tick (uint64_t now);
    void receive (uint32_t from, const contracts::RawControl&, uint64_t now, contracts::Revision packetRevision);
    using Peers = std::array<RawPeerState, contracts::remoteSlots>;
    Peers peers() const noexcept;
    contracts::RawKeys outgoing (uint64_t now) const noexcept;
    bool authorized (uint32_t source, uint32_t epoch, contracts::RawKey, uint64_t now,
                     contracts::Revision packetRevision = 0) const noexcept;
    bool acceptFrame (uint32_t source, uint32_t epoch, contracts::RawKey, uint64_t firstFrame, uint64_t now,
                      contracts::Revision packetRevision, bool* recovered = nullptr) noexcept;
    bool nextNack (uint32_t source, uint64_t cursor, uint64_t now, contracts::RawNack&) noexcept;
    bool acceptNack (uint32_t from, const contracts::RawNack&, uint64_t now, contracts::Revision) noexcept;

private:
    using Message = contracts::RawControl;
    using Command = contracts::RawCommand;
    using Reason = contracts::RawReason;
    struct Probe
    {
        unsigned attempts = 0;
        uint64_t next = 0;
        bool asked = false, known = false, timedOut = false;
        uint8_t features = 0;
    };
    // One directed requester/source pair. Keep its high-water mark even after stop/expiry.
    struct Path
    {
        uint32_t requester = 0, source = 0, epoch = 0;
        Probe probe;
        uint64_t ended = 0, id = 0, handle = 0;
        contracts::Revision requestRevision = 0; // first start on confirmed links, also covers its stop
        RawStatus status = RawStatus::stopped;
        Reason reason = Reason::none;
        uint32_t renewal = 0, confirmed = 0;
        uint64_t deadline = 0, next = 0, retry = 0, stopUntil = 0;
        static constexpr size_t window = 1024;
        uint64_t newest = 0, nextNack = 0, nextReply = 0;
        std::bitset<window> seen, missing, requested; // by age, bit zero is newest
        std::array<uint64_t, window> due {}; // by absolute packet number modulo window
        bool live() const noexcept { return status == RawStatus::approved || status == RawStatus::requesting; }
        void finish (RawStatus, Reason = Reason::none) noexcept;
        void begin (uint64_t number, uint64_t now) noexcept;
    };
    struct Member
    {
        uint32_t id = 0, generation = 0;
        contracts::Revision acknowledged = 0;
        bool connected = false, web = false;
    };
    using Paths = std::array<Path, contracts::maxParticipants * contracts::remoteSlots>;
    Path* path (uint32_t requester, uint32_t source) noexcept;
    const Path* path (uint32_t requester, uint32_t source) const noexcept;
    const Member* member (uint32_t) const noexcept;
    bool ready (const Path&, uint64_t requestId, contracts::Revision packetRevision = 0) const noexcept;
    RawStatus support (const Path&) const noexcept;
    void emit (const Path&, Command, uint64_t id = 0, uint32_t renewal = 0, Reason = Reason::none);
    void sendTo (uint32_t destination, Message);
    void expire (Path&, uint64_t now);
    void drive (Path&, uint64_t now);
    void forward (Path&, const Message&, uint64_t now);
    void reply (Path&, const Message&, uint64_t now);
    std::atomic<uint64_t> lastIssued { 0 };
    std::array<Member, contracts::maxParticipants> members {};
    Paths paths {};
    uint64_t session = 0;
    contracts::Revision revision = 0;
    uint32_t self = 0;
    Send send;
    uint8_t features;
};
}
