#include "CollabRawControl.h"
#include <algorithm>
#include <utility>

namespace gocue::livemix::collab
{
namespace c = contracts;
namespace
{
constexpr uint64_t leaseMs = 2000, startMs = 3000, renewMs = 500;
constexpr unsigned probeLimit = 5;
bool towardsSource (c::RawCommand cmd)
{
    using C = c::RawCommand;
    return cmd == C::query || cmd == C::start || cmd == C::renew || cmd == C::stop;
}
}

CollabRawControl::CollabRawControl (Send fn, uint8_t bits) : send (std::move (fn)), features (bits) {}

void CollabRawControl::Path::finish (RawStatus result, Reason why) noexcept
{
    ended = std::max (ended, id);
    status = result; reason = why;
    stopUntil = 0;
}
void CollabRawControl::Path::begin (uint64_t number, uint64_t now) noexcept
{
    finish (RawStatus::requesting);
    id = number; deadline = now + startMs;
    requestRevision = 0;
    next = retry = newest = nextNack = nextReply = 0;
    seen.reset(); missing.reset(); requested.reset();
    renewal = confirmed = 0;
}
const CollabRawControl::Member* CollabRawControl::member (uint32_t id) const noexcept
{
    for (const auto& m : members) if (id && m.id == id) return &m;
    return nullptr;
}
const CollabRawControl::Path* CollabRawControl::path (uint32_t r, uint32_t s) const noexcept
{
    for (const auto& p : paths) if (r && p.requester == r && p.source == s) return &p;
    return nullptr;
}
CollabRawControl::Path* CollabRawControl::path (uint32_t r, uint32_t s) noexcept
{
    return const_cast<Path*> (std::as_const (*this).path (r, s));
}

void CollabRawControl::install (const RosterSnapshot& roster, uint32_t local)
{
    if (session != roster.session || self != local) { members = {}; paths = {}; session = roster.session; self = local; }
    revision = roster.revision;
    // A link's ACK belongs to the participant and connection, not to a seat.
    // A device restart changes only paths that use that participant as the source.
    decltype (members) nextMembers {};
    Paths updated {};
    size_t n = 0;
    for (size_t i = 0; i < roster.memberCount; ++i)
    {
        const auto& r = roster.members[i];
        auto& m = nextMembers[i];
        m.id = r.participantId;
        m.connected = r.state == c::ConnectionState::connected;
        m.web = r.kind == c::ParticipantKind::web;
        if (const auto* old = member (m.id); old && old->connected && m.connected && ! old->web && ! m.web)
            m = *old;
        for (size_t j = 0; j < roster.memberCount; ++j)
        {
            const auto& s = roster.members[j];
            if (i == j || (self != c::hostParticipant && self != r.participantId && self != s.participantId)) continue;
            auto& p = updated[n++];
            p.requester = r.participantId; p.source = s.participantId; p.epoch = s.streamEpoch;
            if (const auto* old = path (p.requester, p.source))
            {
                if (! m.connected || s.state != c::ConnectionState::connected) continue;
                if (p.epoch == old->epoch)
                {
                    p = *old;
                    if (p.requester == self && ! p.probe.known) p.probe = {};
                }
                else if (p.requester == self && old->live())
                {
                    p.handle = old->handle;
                    p.status = RawStatus::requesting; // issue a fresh wire id after the epoch change
                }
            }
        }
    }
    members = nextMembers;
    paths = updated;
}

void CollabRawControl::acknowledge (uint32_t id, uint32_t generation)
{
    for (auto& m : members)
        if (m.id == id && ! m.web && id != self && (self == c::hostParticipant || id == c::hostParticipant))
        {
            if (m.generation && m.generation != generation) disconnect (id);
            m.generation = generation;
            m.acknowledged = revision;
        }
}
void CollabRawControl::disconnect (uint32_t id)
{
    for (auto& m : members) if (m.id == id) m.generation = m.acknowledged = 0;
    for (auto& p : paths)
        if (id == c::hostParticipant || p.requester == id || p.source == id)
        {
            p.finish (RawStatus::left);
            p.requestRevision = 0;
            p.probe = {};
        }
}
void CollabRawControl::close()
{
    for (auto& p : paths)
        if (p.requester == self && p.id && (p.live() || p.stopUntil) && ready (p, p.id)) emit (p, Command::stop, p.id);
    members = {}; paths = {}; session = self = revision = 0;
}

bool CollabRawControl::ready (const Path& p, uint64_t id, c::Revision packetRevision) const noexcept
{
    // Only the same request can use a prior ACK. A new probe, id or source
    // epoch needs the current roster on every link of the path.
    const auto required = id && id == p.id && p.requestRevision ? p.requestRevision : revision;
    if (packetRevision && (packetRevision < required || packetRevision > revision)) return false;
    const auto linked = [required] (const Member& m)
    {
        return m.generation && m.acknowledged >= required;
    };
    const auto native = [this, linked] (uint32_t participant)
    {
        const auto* m = member (participant);
        return m && m->connected && ! m->web && (participant == self || self != c::hostParticipant || linked (*m));
    };
    if (! native (p.requester) || ! native (p.source)) return false;
    if (self == c::hostParticipant) return true;
    const auto* host = member (c::hostParticipant);
    return host && host->connected && linked (*host);
}
RawStatus CollabRawControl::support (const Path& p) const noexcept
{
    const auto* source = member (p.source);
    if (! source || ! source->connected) return RawStatus::left;
    if (source->web) return RawStatus::web;
    if (! ready (p, p.id)) return RawStatus::checking;
    if (p.status == RawStatus::approved) return RawStatus::available;
    if (self != c::hostParticipant && p.source != c::hostParticipant)
    {
        // Another guest's raw line can only come through the host. A host that never answers the query is an old
        // LiveMix that drops the new messages: the host has to update, whatever the guest runs.
        const auto* host = path (self, c::hostParticipant);
        if (! host || host->probe.timedOut) return RawStatus::hostLegacy;
        if (! host->probe.known) return RawStatus::checking;
        if (! (host->probe.features & c::rawRelay)) return RawStatus::hostLegacy;
    }
    if (p.probe.timedOut) return RawStatus::noResponse;
    if (! p.probe.known) return RawStatus::checking;
    return (p.probe.features & c::rawSend) && (features & c::rawReceive) ? RawStatus::available : RawStatus::legacy;
}
CollabRawControl::Peers CollabRawControl::peers() const noexcept
{
    Peers out {};
    size_t n = 0;
    for (const auto& p : paths)
        if (self && p.requester == self)
            out[n++] = { p.source, p.epoch, support (p), p.status, p.reason, p.handle, p.id };
    return out;
}

void CollabRawControl::sendTo (uint32_t destination, Message m)
{
    const auto* link = member (self == c::hostParticipant ? destination : c::hostParticipant);
    if (! link || ! link->generation || link->web) return;
    m.connectionGeneration = link->generation;
    send (link->id, m);
}
void CollabRawControl::emit (const Path& p, Command cmd, uint64_t id, uint32_t renewal, Reason reason)
{
    Message m;
    m.command = cmd; m.requesterId = p.requester; m.sourceId = p.source; m.sourceEpoch = p.epoch;
    m.requestId = id; m.renewalSeq = renewal; m.reason = reason;
    if (cmd == Command::supports) m.features = features;
    sendTo (towardsSource (cmd) ? p.source : p.requester, m);
}

void CollabRawControl::request (uint32_t source, uint64_t handle, uint64_t now)
{
    auto* p = path (self, source);
    if (! p || ! handle || handle <= p->handle) return;
    if (p->live()) stop (source, p->handle, now);
    p->handle = handle;
    if (p->probe.timedOut) p->probe = {};
    if (auto* host = path (self, c::hostParticipant); host && host->probe.timedOut) host->probe = {};
    p->begin (handle > p->id ? handle : issueId(), now);
    if (support (*p) == RawStatus::web) p->status = RawStatus::web;
    else drive (*p, now);
}
void CollabRawControl::stop (uint32_t source, uint64_t handle, uint64_t now)
{
    auto* p = path (self, source);
    if (! p || ! handle || p->handle != handle || p->stopUntil) return;
    const bool sent = p->live() && p->retry != 0;
    p->finish (RawStatus::stopped);
    if (sent)
    {
        p->stopUntil = now + leaseMs;
        p->retry = 0;
        drive (*p, now);
    }
}
void CollabRawControl::expire (Path& p, uint64_t now)
{
    if (p.live() && p.id && now >= p.deadline)
    {
        const bool stopRemote = p.requester == self && p.retry;
        p.finish (RawStatus::noResponse, Reason::expired);
        if (stopRemote) { p.stopUntil = now + leaseMs; p.retry = 0; }
    }
}
void CollabRawControl::drive (Path& p, uint64_t now)
{
    if (p.status == RawStatus::requesting && ! p.id) p.begin (issueId(), now);
    if (! ready (p, p.id)) return;
    // The relay's own microphone can restart while it carries a guest's lease.
    if (p.status != RawStatus::approved && ! p.stopUntil && self != c::hostParticipant && p.source != c::hostParticipant)
    {
        const auto* host = path (self, c::hostParticipant);
        if (! host || ! host->probe.known || ! (host->probe.features & c::rawRelay))
        {
            const auto state = support (p);
            if (p.live() && state != RawStatus::checking) p.finish (state);
            return;
        }
    }
    auto& q = p.probe;
    if (! q.known && ! q.timedOut && now >= q.next)
    {
        if (q.attempts == probeLimit) q.timedOut = true;
        else
        {
            ++q.attempts; q.next = now + c::controlRetryMs;
            emit (p, Command::query);
        }
    }
    if (p.stopUntil && now >= p.stopUntil) p.stopUntil = 0;
    if (p.stopUntil && now >= p.retry)
    {
        p.retry = now + c::controlRetryMs;
        emit (p, Command::stop, p.id);
    }
    if (! p.live()) return;
    if (p.status == RawStatus::requesting)
    {
        const auto state = support (p);
        if (state == RawStatus::checking) return;
        if (state != RawStatus::available) { p.finish (state); return; }
        if (now >= p.retry)
        {
            if (! p.requestRevision) p.requestRevision = revision;
            p.retry = now + c::controlRetryMs;
            emit (p, Command::start, p.id);
        }
    }
    else
    {
        if (p.renewal == p.confirmed && now >= p.next)
        {
            ++p.renewal; p.retry = 0; p.next = now + renewMs;
        }
        if (p.renewal != p.confirmed && now >= p.retry)
        {
            p.retry = now + c::controlRetryMs;
            emit (p, Command::renew, p.id, p.renewal);
        }
    }
}
void CollabRawControl::tick (uint64_t now)
{
    for (auto& p : paths)
    {
        if (! p.requester) continue;
        expire (p, now);
        if (p.requester == self) drive (p, now);
    }
}

void CollabRawControl::receive (uint32_t from, const Message& m, uint64_t now, c::Revision packetRevision)
{
    if (! validRawControl (m)) return;
    const auto* link = member (from);
    auto* p = path (m.requesterId, m.sourceId);
    if (! p || ! link || link->generation != m.connectionGeneration || p->epoch != m.sourceEpoch
        || ! ready (*p, m.requestId, packetRevision)) return;
    const bool requestSide = towardsSource (m.command);
    const auto origin = requestSide ? p->requester : p->source;
    if (origin == self || from != (self == c::hostParticipant ? origin : c::hostParticipant)) return;
    expire (*p, now);
    if (requestSide) forward (*p, m, now);
    else reply (*p, m, now);
}

void CollabRawControl::forward (Path& p, const Message& m, uint64_t now)
{
    const bool relay = p.source != self;
    const auto id = m.requestId;
    if (m.command == Command::query)
    {
        p.probe.asked = true;
        // A fresh request after lost probes can also restore the host's
        // independent confirmation of the requester's receive capability.
        if (self == c::hostParticipant)
            if (auto* reverse = path (self, p.requester); reverse && reverse->probe.timedOut) reverse->probe = {};
        if (! relay) emit (p, Command::supports);
        else if (features & c::rawRelay) sendTo (p.source, m);
        return;
    }
    if (m.command == Command::stop)
    {
        // A stop can win the race against the very first start.
        if (id >= p.id)
        {
            if (id > p.id) p.requestRevision = 0;
            p.finish (RawStatus::stopped);
            p.id = p.ended = id;
        }
        if (relay) sendTo (p.source, m);
        else emit (p, Command::stopped, id);
        return;
    }
    if (id <= p.ended || id < p.id)
    {
        emit (p, Command::rejected, id, 0, Reason::ended); return;
    }
    if (m.command == Command::start)
    {
        if (! p.probe.asked) return;
        if (relay)
        {
            const auto* requester = path (self, p.requester);
            if (! requester || ! requester->probe.known || ! p.probe.known) return;
            if (! (features & c::rawRelay) || ! (requester->probe.features & c::rawReceive)
                || ! (p.probe.features & c::rawSend))
            {
                emit (p, Command::rejected, id, 0, Reason::relayUnavailable); return;
            }
        }
        else if (! (features & c::rawSend))
        {
            emit (p, Command::rejected, id, 0, Reason::unsupported); return;
        }
        if (id > p.id)
        {
            p.begin (id, now);
            p.requestRevision = revision;
            p.deadline = now + leaseMs;
            if (! relay) p.status = RawStatus::approved;
        }
        // Repeat the response, never move the lease on duplicate starts.
        if (relay) sendTo (p.source, m);
        else emit (p, Command::started, id);
        return;
    }
    if (p.id != id || p.status != RawStatus::approved)
    {
        emit (p, Command::rejected, id, 0, Reason::expired); return;
    }
    if (m.renewalSeq < p.renewal) return;
    if (m.renewalSeq > p.renewal)
    {
        p.renewal = m.renewalSeq;
        p.deadline = now + leaseMs;
    }
    if (relay) sendTo (p.source, m);
    else emit (p, Command::renewed, id, p.renewal);
}

void CollabRawControl::reply (Path& p, const Message& m, uint64_t now)
{
    const bool relay = p.requester != self;
    if (m.command == Command::supports)
    {
        if (relay ? ! p.probe.asked : p.probe.attempts == 0 || p.probe.timedOut) return;
        p.probe.known = true; p.probe.features = m.features;
        if (relay) sendTo (p.requester, m);
        return;
    }
    if (p.id != m.requestId) return;
    if (m.command == Command::stopped)
    {
        if (p.live()) return;
        p.stopUntil = 0;
    }
    else if (! p.live()) return;
    else if (m.command == Command::rejected)
        p.finish (RawStatus::rejected, m.reason);
    else if (m.command == Command::started)
    {
        if (p.status == RawStatus::requesting)
        {
            p.status = RawStatus::approved;
            p.next = now + renewMs;
            if (! relay) p.deadline = now + leaseMs;
        }
    }
    else if (m.command == Command::renewed)
    {
        if (p.status != RawStatus::approved || m.renewalSeq != p.renewal) return;
        if (p.confirmed != p.renewal)
        {
            p.confirmed = p.renewal;
            if (! relay) p.deadline = now + leaseMs;
        }
    }
    if (relay) sendTo (p.requester, m);
}

bool CollabRawControl::authorized (uint32_t source, uint32_t epoch, c::RawKey key, uint64_t now,
                                   c::Revision packetRevision) const noexcept
{
    const auto* p = path (key.requesterId, source);
    return p && p->epoch == epoch && p->status == RawStatus::approved && p->id == key.requestId
        && now < p->deadline && ready (*p, key.requestId, packetRevision);
}
c::RawKeys CollabRawControl::outgoing (uint64_t now) const noexcept
{
    c::RawKeys out {};
    size_t n = 0;
    for (const auto& p : paths)
        if (self && p.source == self && authorized (self, p.epoch, { p.requester, p.id }, now))
            out[n++] = { p.requester, p.id }; // roster is sorted by participant id
    return out;
}
bool CollabRawControl::acceptFrame (uint32_t source, uint32_t epoch, c::RawKey key, uint64_t frame, uint64_t now,
                                    c::Revision packetRevision, bool* recovered) noexcept
{
    if (! authorized (source, epoch, key, now, packetRevision)) return false;
    auto& p = *path (key.requesterId, source);
    const auto packet = frame / framesPerPacket;
    if (packet > p.newest)
    {
        const auto delta = (size_t) std::min<uint64_t> (packet - p.newest, Path::window);
        const bool started = p.seen.any();
        p.seen <<= delta;
        if (key.requesterId == self && started)
        {
            p.missing <<= delta;
            p.requested <<= delta;
            for (size_t i = 1; i < delta; ++i)
            {
                p.missing.set (i);
                p.due[(packet - i) % Path::window] = now + 12;
            }
        }
        p.newest = packet;
    }
    const auto age = p.newest - packet;
    if (age >= Path::window || p.seen[age]) return false;
    if (recovered) *recovered = p.requested[age];
    p.seen.set (age);
    p.missing.reset (age);
    return true;
}

bool CollabRawControl::nextNack (uint32_t source, uint64_t cursor, uint64_t now, c::RawNack& out) noexcept
{
    auto* p = path (self, source);
    if (! p || p->missing.none() || now < p->nextNack || ! authorized (source, p->epoch, { self, p->id }, now)) return false;
    // Prefer the longest waiting packet. Otherwise the first three masks of
    // an unrepaired burst use every retry slot until the cursor reaches it.
    uint64_t earliest = UINT64_MAX;
    size_t firstAge = Path::window;
    for (size_t age = Path::window; age-- > 0;)
    {
        if (! p->missing[age]) continue;
        const auto packet = p->newest - age, frame = packet * framesPerPacket;
        if (frame < cursor) { p->missing.reset (age); p->requested.reset (age); continue; }
        const auto due = p->due[packet % Path::window];
        if (due <= now && due < earliest) { earliest = due; firstAge = age; }
    }
    p->nextNack = now + 20;
    if (firstAge == Path::window) return false;
    const auto first = p->newest - firstAge;
    out = { { self, p->id }, source, p->epoch, 0, first * framesPerPacket, 0 };
    for (size_t bit = 0; bit < 16 && bit <= firstAge; ++bit)
    {
        const auto age = firstAge - bit;
        auto& due = p->due[(first + bit) % Path::window];
        if (! p->missing[age] || now < due) continue;
        out.mask |= (uint16_t) (1u << bit);
        p->requested.set (age);
        due = now + 60;
    }
    return true;
}

bool CollabRawControl::acceptNack (uint32_t from, const c::RawNack& m, uint64_t now, c::Revision rev) noexcept
{
    const auto* link = member (from);
    if (! link || ! link->generation || link->generation != m.generation
        || (self == c::hostParticipant ? from != m.key.requesterId : from != c::hostParticipant || m.source != self)
        || ! authorized (m.source, m.epoch, m.key, now, rev)) return false;
    auto& p = *path (m.key.requesterId, m.source);
    if (now < p.nextReply) return false;
    p.nextReply = now + 15;
    // A downlink loss means the host has already forwarded this packet. Reopen
    // only the requested bits on that path. Other subscribers still deduplicate.
    if (self != m.source)
        for (int i = 0; i < 16; ++i)
            if (m.mask & (1u << i))
            {
                const auto age = p.newest - (m.firstFrame / framesPerPacket + i);
                if (age < Path::window) p.seen.reset (age);
            }
    return true;
}
}
