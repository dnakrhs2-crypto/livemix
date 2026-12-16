#pragma once

#include <juce_events/juce_events.h>
#include <array>
#include <cstdint>
#include <vector>

namespace gocue::livemix::collab { struct RawPlan; }
namespace gocue::livemix::studio
{
inline constexpr int maxConnectedPartners = 2;

enum class PartnerStatus
{
    absent, checkingSupport, unsupportedLegacy, updateRequired, hostUpdateRequired, webUnsupported,
    readyToArm, requesting, buffering, receiving, recovering, requestFailed, disconnected
};

enum class PartnerFailure { none, rejected, timeout, unavailable, unsupported, hostUnsupported };

struct PartnerPeer
{
    std::uint32_t participantId = 0;
    juce::String nickname;                 // original, trimmed, case-sensitive
    bool web = false, connected = false;
    PartnerStatus support = PartnerStatus::checkingSupport;
    std::uint32_t streamEpoch = 0;
    std::uint64_t connection = 0;          // changes on rejoin / room change, stable across stream restarts
};

struct PartnerRequestState
{
    // buffering = approved, receiving = synchronised raw audio ready (including a silent mic).
    PartnerStatus status = PartnerStatus::requesting;
    PartnerFailure failure = PartnerFailure::none;
    std::uint32_t streamEpoch = 0;
    std::uint64_t missingFrames = 0, concealedFrames = 0, latePackets = 0;
    double lossPercent = 0, longestGapMs = 0;
};

// Message thread only. Notify via partnerChanges.sendChangeMessage() on roster, support,
// epoch or request changes. Queries never consume meters. One request per armed partner.
struct PartnerDirectory
{
    virtual ~PartnerDirectory() = default;
    virtual std::vector<PartnerPeer> peers() const = 0;
    virtual std::uint64_t request (std::uint32_t participantId) = 0; // fresh nonzero id, 0 on failure
    virtual void stop (std::uint32_t participantId, std::uint64_t requestId) = 0;
    // An expired or superseded request must never report receiving.
    virtual PartnerRequestState state (std::uint32_t participantId, std::uint64_t requestId) const = 0;
    juce::ChangeBroadcaster partnerChanges;
};

struct PartnerTrackState : PartnerRequestState
{
    std::uint32_t participantId = 0;
    bool canArm = false, canDisarm = false, armRequested = false, armed = false;
    bool readyToRecord = false, isWeb = false;
    PartnerTrackState() { status = PartnerStatus::absent; }
};

enum class RecordingBlock
{
    none, recording, importing, deviceStopped, rateMismatch, noInput,
    partnerNotReady, tooManyTracks, openFailed, deviceChanged
};

// silentFrames and longestGapFrames describe missing blocks at Capture.
// Received blocks can separately contain PLC and playout zero padding.
struct PartnerTakeQuality
{
    std::uint64_t frames = 0, silentFrames = 0, longestGapFrames = 0;
    std::uint64_t concealedFrames = 0, playoutSilentFrames = 0;
};

// Message-thread publication to StudioEngine. A pending request occupies an input
// with epoch zero, blocking the whole take until it becomes ready or is cancelled.
struct PartnerInput
{
    juce::Uuid trackId = juce::Uuid::null();
    std::uint32_t participantId = 0;
    std::uint64_t requestId = 0;
    std::uint32_t streamEpoch = 0;
    int channels = 0;
    bool operator== (const PartnerInput& other) const noexcept
    {
        return trackId == other.trackId && participantId == other.participantId && requestId == other.requestId
            && streamEpoch == other.streamEpoch && channels == other.channels;
    }
};
using PartnerInputs = std::array<PartnerInput, maxConnectedPartners>;

// Callback-local planar PCM at the recording device rate. Only the raw playout path
// supplies these views. Normal collab views and mixer buffers are different types.
struct PartnerRawBlock
{
    std::uint32_t participantId = 0;
    std::uint64_t requestId = 0;
    std::uint32_t streamEpoch = 0;
    int channels = 0, frames = 0;
    const float* left = nullptr;
    const float* right = nullptr;
    bool available = false;
    int concealedFrames = 0, silentFrames = 0;
    const collab::RawPlan* plan = nullptr;
};
using PartnerRawBlocks = std::array<PartnerRawBlock, maxConnectedPartners>;
}
