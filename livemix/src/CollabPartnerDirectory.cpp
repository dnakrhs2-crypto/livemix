#include "CollabPartnerDirectory.h"
#include "CollabSession.h"
#include <tuple>

namespace gocue::livemix::collab
{
namespace
{
using Status = studio::PartnerStatus;
using Failure = studio::PartnerFailure;

Status support (const CollabSession::StudioPeer& peer)
{
    if (! peer.connected || peer.support == RawStatus::left) return Status::disconnected;
    // Roster ACKs and a source restart can briefly put capability discovery
    // back in checking. An armed track gets its state from its own request.
    if (peer.requestHandle) return Status::readyToArm;
    switch (peer.support)
    {
        case RawStatus::available:
        case RawStatus::web:        return Status::readyToArm;
        case RawStatus::noResponse: return Status::unsupportedLegacy;
        case RawStatus::legacy:     return Status::updateRequired;
        case RawStatus::hostLegacy: return Status::hostUpdateRequired;
        default:                    return Status::checkingSupport;
    }
}

studio::PartnerPeer translate (const CollabSession::StudioPeer& p)
{
    const auto status = support (p);
    return { p.participantId, p.nickname.trim(), p.kind == contracts::ParticipantKind::web,
             status != Status::disconnected, status, p.streamEpoch, p.connection };
}
}

CollabPartnerDirectory::CollabPartnerDirectory (CollabSession& source)
    : session (source), previous (readEntries())
{
    startTimerHz (20);
}
CollabPartnerDirectory::~CollabPartnerDirectory() { stopTimer(); }

std::vector<studio::PartnerPeer> CollabPartnerDirectory::peers() const
{
    std::vector<studio::PartnerPeer> result;
    for (const auto& p : session.getStudioPeers()) result.push_back (translate (p));
    return result;
}

uint64_t CollabPartnerDirectory::request (uint32_t participantId)
{
    return session.requestPartnerRaw (participantId);
}

void CollabPartnerDirectory::stop (uint32_t participantId, uint64_t handle)
{
    session.stopPartnerRaw (participantId, handle);
}

studio::PartnerRequestState CollabPartnerDirectory::state (uint32_t participantId, uint64_t handle) const
{
    // Always query the current lease, including StudioEngine's two preflight
    // checks. The notification cache cannot authorise a recording.
    const auto raw = session.getPartnerRawState (participantId, handle);
    if (! handle || raw.handle != handle || raw.participantId != participantId)
        return { Status::disconnected };
    const auto& p = raw.playout;
    studio::PartnerRequestState result { Status::disconnected, Failure::none, raw.sourceEpoch, p.missingFrames,
                                         p.concealedFrames, p.latePackets, p.lossPercent, p.longestGapMs };
    switch (raw.status)
    {
        case RawStatus::approved:
        case RawStatus::web:
            result.status = p.playback == RawPlayback::receiving ? Status::receiving
                          : p.playback == RawPlayback::recovering ? Status::recovering : Status::buffering;
            break;
        case RawStatus::requesting:
            result.status = p.playback == RawPlayback::recovering ? Status::recovering : Status::requesting;
            break;
        case RawStatus::rejected:
        case RawStatus::noResponse:
        case RawStatus::legacy:
        case RawStatus::hostLegacy:
            result.status = Status::requestFailed;
            if (raw.status == RawStatus::noResponse || raw.reason == contracts::RawReason::expired)
                result.failure = Failure::timeout;
            else if (raw.status == RawStatus::legacy) result.failure = Failure::unsupported;
            else if (raw.status == RawStatus::hostLegacy) result.failure = Failure::hostUnsupported;
            else result.failure = Failure::rejected;
            break;
        default: break;
    }
    return result;
}

bool CollabPartnerDirectory::Entry::operator== (const Entry& other) const
{
    const auto fields = [] (const Entry& e)
    {
        const auto& p = e.peer;
        const auto& r = e.request;
        return std::tie (p.participantId, p.nickname, p.web, p.connected, p.support, p.streamEpoch, p.connection,
                         e.handle, r.status, r.failure, r.streamEpoch, r.missingFrames, r.concealedFrames,
                         r.latePackets, r.lossPercent, r.longestGapMs);
    };
    return fields (*this) == fields (other);
}

std::vector<CollabPartnerDirectory::Entry> CollabPartnerDirectory::readEntries() const
{
    std::vector<Entry> result;
    for (const auto& p : session.getStudioPeers())
    {
        Entry entry { translate (p), p.requestHandle, {} };
        if (entry.handle) entry.request = state (p.participantId, entry.handle);
        result.push_back (std::move (entry));
    }
    return result;
}

void CollabPartnerDirectory::timerCallback()
{
    auto next = readEntries();
    if (next == previous) return;
    previous = std::move (next);
    partnerChanges.sendChangeMessage();
}
}
