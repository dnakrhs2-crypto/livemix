#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "CollabTransport.h"
#include "CollabAudio.h"
#include <chrono>
#include <thread>

namespace gocue::tests
{
using namespace livemix::collab;
namespace c = livemix::collab::contracts;
namespace
{
// Same host control datagram as tests/livemix017/r6/unit.mjs.
juce::MemoryBlock timeLimitPacket()
{
    juce::MemoryBlock packet;
    packet.loadFromHexString ("4c4d4342 02110000 8070605040302010 01000000 2a000000 0000000000000000 "
                              "00001000 01000000 00000000 01000000 01000000 04030201 e0930400 40e20100");
    return packet;
}
uint64_t stamp()
{
    return (uint64_t) std::chrono::duration_cast<std::chrono::nanoseconds> (std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool until (const std::function<bool()>& condition, int timeout = 3000)
{
    const auto end = stamp() + (uint64_t) timeout * 1000000;
    do { if (condition()) return true; std::this_thread::sleep_for (std::chrono::milliseconds (10)); } while (stamp() < end);
    return condition();
}
RosterSnapshot room (std::initializer_list<uint32_t> ids, bool web = false)
{
    RosterSnapshot r; r.session = 0x1020304050607080ULL; r.revision = 1;
    for (auto id : ids)
    {
        auto& m = r.members[r.memberCount++]; m.participantId = id; m.capabilities = 31;
        m.nickname = "person " + juce::String (id); m.appVersion = "0.17.0"; m.state = c::ConnectionState::connected;
    }
    if (web) { r.members[r.memberCount - 1].kind = c::ParticipantKind::web; r.members[r.memberCount - 1].appVersion.clear(); }
    return r;
}
struct Record
{
    c::HeaderV2 h;
    std::array<uint8_t, 720> payload {};
};
struct Trace
{
    explicit Trace (uint32_t id) : self (id) {}
    uint32_t self;
    std::array<std::atomic<unsigned>, 16> origins {};
    std::array<std::atomic<int>, 16> states {};
    std::atomic<unsigned> errors { 0 }, rosterCalls { 0 }, revision { 0 }, members { 0 };
    std::atomic<unsigned> timeLimitCalls { 0 };
    std::atomic<c::TimeLimit::State> limitState { c::TimeLimit::State::none };
    std::array<Record, 512> records;
    std::array<Record, 512> rawRecords {};
    bool comparePairedPcm = false;
    std::atomic<size_t> rawSize { 0 };
    std::atomic<size_t> size { 0 };
    void audio (const c::HeaderV2& h, const uint8_t* p)
    {
        if (h.origin == self || h.origin >= origins.size() || h.frames != 120) { ++errors; return; }
        std::array<float, 120> left, right;
        left.fill ((float) h.origin / 16); right.fill (-(float) h.origin / 32);
        std::array<uint8_t, 720> expected {};
        if (h.flags == c::Flags::monoPcm16) packPcm16 (expected.data(), left.data(), 120);
        else packPcm24 (expected.data(), left.data(), right.data(), 120);
        if (! comparePairedPcm && ! std::equal (expected.begin(), expected.begin() + h.payloadBytes, p)) ++errors;
        const auto n = size.load (std::memory_order_relaxed);
        if (n < records.size())
        {
            records[n].h = h; std::copy_n (p, h.payloadBytes, records[n].payload.data());
            size.store (n + 1, std::memory_order_release);
        }
        ++origins[h.origin];
    }
    CollabTransport::V2Callbacks callbacks()
    {
        return {
            [this] (const c::HeaderV2& h, const uint8_t* p, uint64_t) { audio (h, p); },
            [this] (const RosterSnapshot& r) { revision = r.revision; members = (unsigned) r.memberCount; ++rosterCalls; },
            [this] (uint32_t id, CollabTransport::State s) { if (id < states.size()) states[id] = (int) s; },
            {},
            [this] (const auto& h, const c::RawAudioView& v, uint64_t)
            {
                if (h.kind != c::Kind::rawAudio || v.keys[0].requesterId != self || v.keys[1].requestId || ! v.pcm)
                    ++errors;
                const auto n = rawSize.load();
                if (n < rawRecords.size() && v.pcm)
                {
                    rawRecords[n].h = h; std::copy_n (v.pcm, 720, rawRecords[n].payload.data());
                    rawSize.store (n + 1);
                }
            },
            [this] (const c::TimeLimit& limit) { limitState = limit.state; ++timeLimitCalls; }
        };
    }
    // The paired tests feed the raw input with L/R exchanged. This compares
    // every PCM24 byte, including ASRC startup after a device-rate change.
    bool paired (size_t n) const
    {
        const auto& rec = rawRecords[n];
        const auto* normal = find (rec.h.origin, rec.h.seq, rec.h.streamEpoch);
        if (! normal || normal->h.firstFrame != rec.h.firstFrame || normal->h.session != rec.h.session) return false;
        for (size_t i = 0; i < 720; ++i)
            if (rec.payload[i] != normal->payload[i % 6 < 3 ? i + 3 : i - 3]) return false;
        return true;
    }
    const Record* find (uint32_t origin, uint32_t seq, uint32_t epoch = 1) const
    {
        const auto end = size.load (std::memory_order_acquire);
        for (size_t n = 0; n < end; ++n)
            if (records[n].h.origin == origin && records[n].h.seq == seq && records[n].h.streamEpoch == epoch) return &records[n];
        return nullptr;
    }
};
struct Node
{
    explicit Node (uint32_t who) : id (who), trace (std::make_unique<Trace> (who)), audio ("Local\\LiveMix.R3." + juce::String (who))
    {
        audio.prepare (48000, 120); audio.attach (transport);
        left.fill ((float) id / 16); right.fill (-(float) id / 32);
    }
    ~Node() { transport.stop(); audio.detach(); }
    uint32_t id;
    std::unique_ptr<Trace> trace;
    CollabAudio audio;
    CollabTransport transport;
    std::array<float, 120> left, right;
    CollabTransport::Address address() const { return { "127.0.0.1", transport.getLocalPort() }; }
    void start (const RosterSnapshot& r, const std::vector<CollabTransport::V2Peer>& peers)
    {
        transport.configureV2 (id, r, peers, trace->callbacks());
        if (id == 1) transport.startHost (r.session, { "host", "0.17.0" });
        else transport.startGuest (r.session, peers[0].candidates, { "guest", "0.17.0" });
    }
    void push() { audio.pushLocal (left.data(), right.data(), 120, { audio.rawTicket(), right.data(), left.data() }); }
};
void pump (std::initializer_list<Node*> nodes, int blocks = 40)
{
    for (int n = 0; n < blocks; ++n)
    {
        for (auto* node : nodes) node->push();
        std::this_thread::sleep_for (std::chrono::milliseconds (3));
    }
}
struct Raw
{
    Raw()
    {
        socket = ::socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in a {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
        bind (socket, (const sockaddr*) &a, sizeof (a)); int length = sizeof (a);
        getsockname (socket, (sockaddr*) &a, &length); port = ntohs (a.sin_port);
        u_long nonblocking = 1; ioctlsocket (socket, FIONBIO, &nonblocking);
    }
    ~Raw() { close(); }
    SOCKET socket = INVALID_SOCKET;
    int port = 0;
    std::array<uint8_t, 1200> data {};
    void close() { if (socket != INVALID_SOCKET) { closesocket (socket); socket = INVALID_SOCKET; } }
    void send (int toPort, const uint8_t* p, size_t bytes)
    {
        sockaddr_in a {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl (INADDR_LOOPBACK); a.sin_port = htons ((u_short) toPort);
        sendto (socket, (const char*) p, (int) bytes, 0, (const sockaddr*) &a, sizeof (a));
    }
    void send (int toPort, const Header& h, const uint8_t* p = nullptr)
    {
        std::array<uint8_t, 1200> d; send (toPort, d.data(), writePacket (d.data(), d.size(), h, p));
    }
    void send (int toPort, const c::HeaderV2& h, const uint8_t* p = nullptr)
    {
        std::array<uint8_t, 1200> d; send (toPort, d.data(), writePacketV2 (d.data(), d.size(), h, p));
    }
    unsigned queries = 0, rawAudio = 0;
    int receive()
    {
        const int bytes = recv (socket, (char*) data.data(), (int) data.size(), 0);
        if (bytes >= 48 && data[4] == 2)
        {
            if (data[5] == 14 && bytes == 80 && data[49] == (uint8_t) c::RawCommand::query) ++queries;
            if (data[5] == 15) ++rawAudio;
        }
        return bytes;
    }
    bool v2 (c::Kind kind, c::HeaderV2& h, int timeout = 2000, uint32_t revision = 0)
    {
        return until ([&]
        {
            const auto bytes = receive(); const uint8_t* p = nullptr;
            return bytes > 0 && readPacketV2 (data.data(), (size_t) bytes, h, p) && h.kind == kind
                && (revision == 0 || h.rosterRevision == revision);
        }, timeout);
    }
};
c::HeaderV2 control (c::Kind kind, const RosterSnapshot& r, uint32_t id)
{
    c::HeaderV2 h; h.kind = kind; h.session = r.session; h.origin = h.linkSender = id; h.rosterRevision = r.revision; return h;
}
c::HeaderV2 audioHeader (const RosterSnapshot& r, uint32_t id, uint32_t seq, bool mono = false)
{
    auto h = control (c::Kind::audio, r, id); h.flags = mono ? c::Flags::monoPcm16 : c::Flags::stereoPcm24;
    h.streamEpoch = 1; h.seq = seq; h.firstFrame = (uint64_t) seq * 120; h.frames = 120; h.payloadBytes = mono ? 240 : 720; return h;
}
std::array<uint8_t, 720> samples (uint32_t id, bool mono = false)
{
    std::array<float, 120> l, r; l.fill ((float) id / 16); r.fill (-(float) id / 32);
    std::array<uint8_t, 720> pcm {};
    if (mono) packPcm16 (pcm.data(), l.data(), 120); else packPcm24 (pcm.data(), l.data(), r.data(), 120);
    return pcm;
}
// Separate producers: the transport writes controls; the test writes injections.
// Only the fake web thread calls receiveWebPacket, like a real PeerConnection.
template <size_t N> struct Mailbox
{
    struct Message { std::array<uint8_t, 1200> data {}; size_t bytes = 0; };
    std::array<Message, N> messages;
    std::atomic<size_t> read { 0 }, write { 0 };
    bool push (const uint8_t* data, size_t bytes)
    {
        auto w = write.load(); if (w - read.load() == N) return false;
        auto& m = messages[w % N]; std::copy_n (data, bytes, m.data.data()); m.bytes = bytes; write.store (w + 1); return true;
    }
    bool pop (Message& m)
    {
        auto r = read.load(); if (r == write.load()) return false;
        m = messages[r % N]; read.store (r + 1); return true;
    }
};
struct FakeWeb
{
    FakeWeb (CollabTransport& t, uint32_t who) : host (t), id (who), trace (std::make_unique<Trace> (who))
    {
        worker = std::thread ([this]
        {
            Mailbox<64>::Message m;
            while (! stopping.load())
            {
                // A page in the background answers nothing (its queued controls wait, as the browser's would).
                while (! paused.load() && controls.pop (m))
                {
                    c::HeaderV2 h; const uint8_t* payload = nullptr;
                    if (! readPacketV2 (m.data.data(), m.bytes, h, payload)) { ++trace->errors; continue; }
                    if (h.kind == c::Kind::roster)
                    {
                        RosterSnapshot r;
                        if (! readRoster (payload, h.payloadBytes, h.session, h.rosterRevision, id, r)) { ++trace->errors; continue; }
                        revision = h.rosterRevision; ++rosters;
                        if (holdAck.load()) continue;
                        h.kind = c::Kind::rosterAck; h.payloadBytes = 0;
                    }
                    else if (h.kind == c::Kind::ping) h.kind = c::Kind::pong;
                    else continue;
                    h.origin = h.linkSender = id; host.receiveWebPacket (h, payload, stamp());
                }
                while (injections.pop (m))
                {
                    c::HeaderV2 h; const uint8_t* payload = nullptr;
                    if (readPacketV2 (m.data.data(), m.bytes, h, payload)) host.receiveWebPacket (h, payload, stamp());
                }
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
            }
        });
    }
    ~FakeWeb() { stopping = true; worker.join(); }
    CollabTransport& host;
    uint32_t id;
    std::unique_ptr<Trace> trace;
    Mailbox<64> controls, injections;
    std::atomic<bool> stopping { false }, holdAck { false }, congested { false }, paused { false };
    std::atomic<unsigned> rosters { 0 }, revision { 0 };
    std::thread worker;
    CollabTransport::WebLinkSend senders()
    {
        return {
            [this] (const uint8_t* p, size_t n)
            {
                if (congested.load()) return false;
                c::HeaderV2 h; const uint8_t* payload = nullptr;
                if (readPacketV2 (p, n, h, payload) && h.kind == c::Kind::audio) trace->audio (h, payload); else ++trace->errors;
                return true;
            },
            [this] (const uint8_t* p, size_t n)
            {
                if (n >= 6 && (p[5] == 14 || p[5] == 15)) { ++trace->errors; return false; }
                return controls.push (p, n);
            }
        };
    }
    void inject (const c::HeaderV2& h, const uint8_t* payload = nullptr)
    {
        std::array<uint8_t, 1200> d; const auto bytes = writePacketV2 (d.data(), d.size(), h, payload);
        injections.push (d.data(), bytes);
    }
};
}

class LiveMixCollabV2Tests : public juce::UnitTest
{
public:
    LiveMixCollabV2Tests() : UnitTest ("LiveMix Collab v2", "LiveMix") {}
    void runTest() override
    {
        beginTest ("raw loopback B records C through A, A joins, one upload, independent cancellation and epoch restart");
        {
            Node host (1), b (2), source (3);
            host.trace->comparePairedPcm = b.trace->comparePairedPcm = true;
            for (auto* node : { &host, &b, &source }) expect (node->transport.open (0, true).isEmpty());
            auto r = room ({ 1, 2, 3 });
            host.start (r, { { 2, 22, { b.address() } }, { 3, 33, { source.address() } } });
            b.start (r, { { 1, 22, { host.address() } } }); source.start (r, { { 1, 33, { host.address() } } });
            expect (until ([&] { return b.transport.getRawPeer (3).support == RawStatus::available; }));
            pump ({ &source }, 4);
            expect (source.transport.getRawStats().sent == 0 && source.audio.rawTicket() == 0);
            const auto bh = b.transport.requestPartnerRaw (3);
            expect (until ([&] { return bh && b.transport.getRawPeer (3).status == RawStatus::approved && source.audio.rawTicket(); }));
            pump ({ &source }, 8);
            expect (until ([&] { return b.trace->rawSize == 8; }));
            expect (host.trace->rawSize == 0 && host.transport.getRawStats().delivered == 0 && host.transport.getRawStats().relayed == 8);
            const auto oldTicket = source.audio.rawTicket();
            const auto ah = host.transport.requestPartnerRaw (3);
            expect (until ([&] { return host.transport.getRawPeer (3).status == RawStatus::approved && source.audio.rawTicket() != oldTicket; }));
            pump ({ &source }, 8);
            expect (until ([&] { return b.trace->rawSize == 16 && host.trace->rawSize == 8; }));
            expectEquals (source.transport.getRawStats().sent, uint64_t (16));
            const auto joint = source.audio.rawTicket();
            host.transport.stopPartnerRaw (3, ah);
            expect (until ([&] { return source.audio.rawTicket() && source.audio.rawTicket() != joint; }));
            pump ({ &source }, 8);
            expect (until ([&] { return b.trace->rawSize == 24; }));
            expectEquals (host.trace->rawSize.load(), size_t (8));
            source.audio.prepare (44100, 257);
            expect (until ([&]
            {
                const auto state = b.transport.getRawPeer (3);
                return state.handle == bh && state.requestId > bh && state.sourceEpoch == 2
                    && state.status == RawStatus::approved && source.audio.rawTicket();
            }));
            pump ({ &source }, 12);
            expect (until ([&] { return b.trace->rawSize > 30; }));
            bool paired = true;
            for (auto* n : { &host, &b })
            {
                const auto count = n->trace->rawSize.load();
                for (size_t i = 0; i < count; ++i)
                {
                    const auto& h = n->trace->rawRecords[i].h;
                    paired &= h.origin == 3 && h.linkSender == (n == &host ? 3u : 1u) && n->trace->paired (i);
                }
            }
            expect (paired, "paired header and stereo PCM");
            expect (! b.trace->errors && ! host.trace->errors, "origin and subscription");
            b.transport.stopPartnerRaw (3, bh);
            expect (until ([&] { return ! source.audio.rawTicket(); }));
            const auto sent = source.transport.getRawStats().sent;
            pump ({ &source }, 8);
            expect (sent == source.transport.getRawStats().sent && ! source.transport.getRawStats().droppedOutput);
        }

        beginTest ("raw and ordinary v2 headers share the final transport clock for every device and wire rate");
        for (uint32_t wire : { 44100u, 48000u })
            for (uint32_t rate : { 44100u, 48000u, 96000u })
            {
                Node host (1), source (2);
                host.trace->comparePairedPcm = true;
                auto r = room ({ 1, 2 }); r.wireRate = wire; r.members[1].deviceRate = rate;
                expect (source.audio.setWireRate (wire)); source.audio.prepare (rate, 2048);
                expect (host.transport.open (0, true).isEmpty() && source.transport.open (0, true).isEmpty());
                host.start (r, { { 2, 22, { source.address() } } });
                source.transport.configureV2 (2, r, { { 1, 22, { host.address() } } }, source.trace->callbacks());
                source.transport.startGuest (r.session, { host.address() }, { "guest", "0.17.0", 0, 0, rate, wire });
                expect (until ([&] { return host.transport.getRawPeer (2).support == RawStatus::available; }));
                host.transport.requestPartnerRaw (2);
                expect (until ([&] { return host.transport.getRawPeer (2).status == RawStatus::approved && source.audio.rawTicket(); }));
                std::array<float, 2048> l {}, rr {};
                l.fill (0.125f); rr.fill (-0.0625f);
                for (int n : { 32, 64, 120, 128, 256, 512, 1024, 2048, 17, 119, 121, 257 })
                    source.audio.pushLocal (l.data(), rr.data(), n, { source.audio.rawTicket(), rr.data(), l.data() });
                const auto count = (size_t) (std::ceil (4698.0 * wire / rate) / 120);
                expect (until ([&] { return host.trace->rawSize >= count && host.trace->size >= count; }));
                bool paired = host.trace->rawSize == count && host.trace->size == count;
                for (size_t i = 0; paired && i < count; ++i)
                {
                    const auto& h = host.trace->rawRecords[i].h;
                    const auto& regular = host.trace->records[i].h;
                    paired = h.seq == i && regular.seq == h.seq && regular.streamEpoch == h.streamEpoch
                        && regular.firstFrame == h.firstFrame && h.firstFrame == i * 120 && host.trace->paired (i);
                }
                expect (paired, "device " + juce::String (rate) + " room " + juce::String (wire));
            }

        beginTest ("a single oversized native burst drops oldest raw separately and leaves the ordinary queue at 64");
        {
            Node host (1), b (2);
            expect (host.transport.open (0, true).isEmpty() && b.transport.open (0, true).isEmpty());
            const auto r = room ({ 1, 2 });
            host.start (r, { { 2, 22, { b.address() } } }); b.start (r, { { 1, 22, { host.address() } } });
            expect (until ([&] { return b.transport.getRawPeer (1).support == RawStatus::available; }));
            b.transport.requestPartnerRaw (1);
            expect (until ([&] { return b.transport.getRawPeer (1).status == RawStatus::approved && host.audio.rawTicket(); }));
            std::vector<float> left (66 * 120, 1.0f / 16), right (left.size(), -1.0f / 32);
            host.audio.pushLocal (left.data(), right.data(), (int) left.size(), { host.audio.rawTicket(), right.data(), left.data() });
            expect (until ([&] { return host.transport.getRawStats().sent == 64 && b.trace->rawSize && b.trace->size; }));
            expect (host.transport.getStats (2).droppedAudio == 2 && host.transport.getRawStats().droppedOutput == 2);
            if (b.trace->size && b.trace->rawSize)
                expect (b.trace->records[0].h.seq == 2 && b.trace->rawRecords[0].h.seq == 2);
        }

        beginTest ("three loopback natives receive each origin, never self; bye and seat reuse keep the other link alive");
        {
            Node host (1), b (2), d (3);
            expect (host.transport.open (0, true).isEmpty()); expect (b.transport.open (0, true).isEmpty()); expect (d.transport.open (0, true).isEmpty());
            auto r = room ({ 1, 2, 3 });
            host.start (r, { { 2, 22, { b.address() } }, { 3, 33, { d.address() } } });
            b.start (r, { { 1, 22, { host.address() } } }); d.start (r, { { 1, 33, { host.address() } } });
            expect (until ([&] { return host.transport.getStats (2).v2 && host.transport.getStats (3).v2
                && b.transport.getStats (1).v2 && d.transport.getStats (1).v2; }));
            pump ({ &host, &b, &d });
            expect (until ([&] { return host.trace->origins[2] >= 30 && host.trace->origins[3] >= 30
                && b.trace->origins[1] >= 30 && b.trace->origins[3] >= 30 && d.trace->origins[1] >= 30 && d.trace->origins[2] >= 30; }));
            for (auto* n : { &host, &b, &d })
            {
                expectEquals (n->trace->errors.load(), 0u); expectEquals (n->trace->origins[n->id].load(), 0u);
                const auto count = n->trace->size.load();
                bool headersValid = true;
                for (size_t k = 0; k < count; ++k)
                {
                    const auto& h = n->trace->records[k].h;
                    headersValid &= h.firstFrame == (uint64_t) h.seq * 120 && h.streamEpoch == 1 && h.flags == c::Flags::stereoPcm24
                        && h.linkSender == (n->id == 1 ? h.origin : 1u);
                }
                expect (headersValid);
            }
            const auto* source = host.trace->find (2, 10); const auto* relayed = d.trace->find (2, 10);
            expect (source != nullptr && relayed != nullptr);
            if (source && relayed) expect (source->payload == relayed->payload && source->h.firstFrame == relayed->h.firstFrame);
            const auto before = b.trace->origins[1].load(); d.transport.stop();
            expect (until ([&] { return host.trace->members == 2 && b.trace->members == 2; }));
            expect (host.transport.getState() == CollabTransport::State::connected && b.transport.getState() == CollabTransport::State::connected);
            pump ({ &host, &b }); expectGreaterThan (b.trace->origins[1].load(), before + 20);
            Node e (4); expect (e.transport.open (0, true).isEmpty());
            r.members[2].participantId = 4; r.members[2].nickname = "replacement"; r.revision = host.trace->revision.load() + 1;
            host.transport.updateRoster (r); host.transport.updatePeers ({ { 2, 22, { b.address() } }, { 4, 44, { e.address() } } });
            e.start (r, { { 1, 44, { host.address() } } });
            expect (until ([&] { return host.transport.getStats (4).v2 && b.trace->revision == r.revision && e.transport.getStats (1).v2; }));
            const auto departed = b.trace->origins[3].load(); pump ({ &host, &b, &e });
            expect (until ([&] { return b.trace->origins[4] >= 30 && e.trace->origins[2] >= 30 && host.trace->origins[4] >= 30; }));
            expectEquals (b.trace->origins[3].load(), departed);
            expectEquals (b.trace->errors.load() + e.trace->errors.load() + host.trace->errors.load(), 0u);
        }

        beginTest ("web roster retries/ACK, individual stereo downlinks, original mono relay, congestion isolation and web bye");
        {
            Node host (1), b (2);
            expect (host.transport.open (0, true).isEmpty()); expect (b.transport.open (0, true).isEmpty());
            auto r = room ({ 1, 2, 3 }, true);
            host.start (r, { { 2, 22, { b.address() } } }); b.start (r, { { 1, 22, { host.address() } } });
            auto web = std::make_unique<FakeWeb> (host.transport, 3); web->holdAck = true;
            host.transport.setWebLink (3, 33, web->senders());
            expect (until ([&] { return host.transport.getStats (2).v2 && web->rosters >= 3; }));
            pump ({ &host, &b });
            expectEquals (web->trace->origins[1].load() + web->trace->origins[2].load(), 0u);
            web->holdAck = false;
            expect (until ([&] { return host.transport.getStats (3).v2; }));
            const auto recording = b.transport.requestPartnerRaw (1);
            expect (until ([&] { return b.transport.getRawPeer (1).status == RawStatus::approved; }));
            pump ({ &host, &b });
            expect (until ([&] { return b.trace->rawSize > 0; }));
            b.transport.stopPartnerRaw (1, recording);
            expect (host.transport.getRawPeer (3).support == RawStatus::web && ! web->trace->errors);
            expect (until ([&] { return web->trace->origins[1] >= 30 && web->trace->origins[2] >= 30; }));
            const auto* source = host.trace->find (2, 50); const auto* down = web->trace->find (2, 50);
            expect (source != nullptr && down != nullptr);
            if (source && down) expect (source->payload == down->payload && down->h.origin == 2 && down->h.linkSender == 1
                && source->h.seq == down->h.seq && source->h.streamEpoch == down->h.streamEpoch && source->h.firstFrame == down->h.firstFrame);
            const auto* hostNative = b.trace->find (1, 50); const auto* hostWeb = web->trace->find (1, 50);
            expect (hostNative != nullptr && hostWeb != nullptr);
            if (hostNative && hostWeb) expect (hostNative->payload == hostWeb->payload && hostNative->h.firstFrame == hostWeb->h.firstFrame);
            auto mono = audioHeader (r, 3, 73, true); const auto pcm = samples (3, true);
            auto forgedWeb = mono; forgedWeb.origin = 2; web->inject (forgedWeb, pcm.data());
            forgedWeb = mono; ++forgedWeb.rosterRevision; web->inject (forgedWeb, pcm.data());
            forgedWeb = mono; forgedWeb.flags = c::Flags::stereoPcm24; forgedWeb.payloadBytes = 720;
            web->inject (forgedWeb, pcm.data()); web->inject (mono, pcm.data());
            expect (until ([&] { return host.trace->origins[3] == 1 && b.trace->origins[3] == 1; }));
            const auto* relay = b.trace->find (3, 73); expect (relay != nullptr);
            if (relay) expect (relay->h.flags == c::Flags::monoPcm16 && relay->h.linkSender == 1 && relay->h.streamEpoch == 1
                && relay->h.firstFrame == mono.firstFrame && std::equal (pcm.begin(), pcm.begin() + 240, relay->payload.begin()));
            expectEquals (web->trace->origins[3].load(), 0u);
            // A slow DataChannel does not stall the UDP link; the web output ring
            // drops its oldest packets and sends recent audio on recovery.
            web->congested = true; const auto before = b.trace->origins[1].load();
            pump ({ &host, &b }, 100);
            expectGreaterThan (b.trace->origins[1].load(), before + 80);
            expect (host.transport.getStats (3).droppedAudio > 0);
            expectEquals ((int) host.transport.getStats (2).droppedAudio, 0);
            const auto webBefore = web->trace->origins[1].load(); web->congested = false; pump ({ &host, &b });
            expectGreaterThan (web->trace->origins[1].load(), webBefore + 20);
            expectEquals (web->trace->errors.load() + host.trace->errors.load() + b.trace->errors.load(), 0u);
            web->inject (control (c::Kind::bye, r, 3));
            expect (until ([&] { return host.trace->members == 2 && b.trace->members == 2; }));
            expect (host.transport.getState() == CollabTransport::State::connected);
            host.transport.stop(); web.reset(); // callbacks are quiescent before the fake is destroyed
        }

        beginTest ("a whole host device block reaches the web link: 1024 and 2048 frames, nothing dropped");
        {
            // 10/27 gom (44.1 kHz, 1024-frame ASIO): the web link kept 8 packets / 20 ms per stream, so the transport
            // dropped the tail of every device block - 6% of the host's audio at 1024 frames, 53% at 2048.
            for (const int block : { 1024, 2048 })
            {
                Node host (1);
                host.audio.prepare (48000, block);
                expect (host.transport.open (0, true).isEmpty());
                auto r = room ({ 1, 3 }, true);
                host.start (r, {});
                auto web = std::make_unique<FakeWeb> (host.transport, 3);
                host.transport.setWebLink (3, 33, web->senders());
                expect (until ([&] { return host.transport.getStats (3).v2; }));
                std::vector<float> left ((size_t) block, 1.0f / 16), right ((size_t) block, -1.0f / 32);
                constexpr int blocks = 6;
                for (int n = 0; n < blocks; ++n)   // device pace: one whole block per period
                {
                    host.audio.pushLocal (left.data(), right.data(), block);
                    std::this_thread::sleep_for (std::chrono::milliseconds (block * 1000 / 48000));
                }
                const auto expected = (unsigned) (blocks * block / 120);
                const auto label = "block " + juce::String (block);
                expect (until ([&] { return web->trace->origins[1].load() >= expected; }), label);
                expectEquals ((int) host.transport.getStats (3).droppedAudio, 0, label);
                expectEquals (web->trace->errors.load(), 0u, label);
                host.transport.stop(); web.reset();
            }
        }

        beginTest ("a web guest silent for six seconds (a phone in the background) keeps its place and is heard again");
        {
            // 10/28: the host dropped a phone guest three seconds after its page went to the background.
            Node host (1);
            expect (host.transport.open (0, true).isEmpty());
            auto r = room ({ 1, 3 }, true);
            host.start (r, {});
            auto web = std::make_unique<FakeWeb> (host.transport, 3);
            host.transport.setWebLink (3, 33, web->senders());
            expect (until ([&] { return host.transport.getStats (3).v2; }));
            web->paused = true;
            std::this_thread::sleep_for (std::chrono::milliseconds (6000));
            expectEquals (host.trace->states[3].load(), (int) CollabTransport::State::connected);
            web->paused = false;
            const auto mono = audioHeader (r, 3, 5, true); const auto pcm = samples (3, true);
            web->inject (mono, pcm.data());
            expect (until ([&] { return host.trace->origins[3].load() == 1; }));
            host.transport.stop(); web.reset();
        }

        beginTest ("bound native link rejects stale raw control and stale audio before the local sink");
        {
            Node host (1); expect (host.transport.open (0, true).isEmpty());
            Raw guest, stranger;
            const auto r = room ({ 1, 2 }); const auto port = host.transport.getLocalPort();
            host.start (r, { { 2, 22, { { "127.0.0.1", guest.port } } } });
            std::array<uint8_t, 128> info {};
            Header hello; hello.kind = Kind::hello; hello.session = r.session; hello.sender = 2;
            hello.payloadBytes = (uint16_t) writePeerInfo (info.data(), { "sender", "0.17.0" });
            guest.send (port, hello, info.data());
            c::HeaderV2 h;
            expect (guest.v2 (c::Kind::offer, h));
            auto offerAck = control (c::Kind::offerAck, r, 2); offerAck.seq = h.seq; offerAck.payloadBytes = 16;
            writeOfferV2 (info.data(), info.size(), { 31, 48000, 1, 22 }); guest.send (port, offerAck, info.data());
            expect (guest.v2 (c::Kind::roster, h));
            auto ack = control (c::Kind::rosterAck, r, 2); ack.seq = h.seq;
            guest.send (port, ack);
            expect (guest.v2 (c::Kind::rawControl, h));
            auto ctrl = control (c::Kind::rawControl, r, 2); ctrl.payloadBytes = 32;
            c::RawControl m { c::RawCommand::supports, c::rawFeatures, {}, 1, 2, 1, 0, 0, 22 };
            writeRawControl (info.data(), info.size(), m); guest.send (port, ctrl, info.data());
            expect (until ([&] { return host.transport.getRawPeer (2).support == RawStatus::available; }));
            const auto id = host.transport.requestPartnerRaw (2);
            expect (guest.v2 (c::Kind::rawControl, h));
            m = { c::RawCommand::started, 0, {}, 1, 2, 1, id, 0, 21 };
            writeRawControl (info.data(), info.size(), m); guest.send (port, ctrl, info.data());
            ++m.connectionGeneration; writeRawControl (info.data(), info.size(), m);
            auto old = ctrl; --old.session; guest.send (port, old, info.data());
            stranger.send (port, ctrl, info.data());
            // A retransmitted start proves that no preceding ACK was accepted.
            expect (guest.v2 (c::Kind::rawControl, h) && guest.data[49] == (uint8_t) c::RawCommand::start);
            guest.send (port, ctrl, info.data());
            expect (until ([&] { return host.transport.getRawPeer (2).status == RawStatus::approved; }));
            const auto pcm = samples (2);
            std::array<uint8_t, c::rawAudioBytes> bytes;
            auto audio = audioHeader (r, 2, 1); audio.kind = c::Kind::rawAudio; audio.payloadBytes = c::rawAudioBytes;
            const auto put = [&] (uint64_t number)
            {
                c::RawAudioView v; v.keys[0] = { 1, number }; v.pcm = pcm.data();
                return writeRawAudio (bytes.data(), bytes.size(), v);
            };
            expect (put (id + 1) == 744); guest.send (port, audio, bytes.data());
            expect (put (id) == 744);
            old = audio; --old.session; guest.send (port, old, bytes.data());
            old = audio; ++old.streamEpoch; guest.send (port, old, bytes.data());
            old = audio; ++old.rosterRevision; guest.send (port, old, bytes.data());
            stranger.send (port, audio, bytes.data());
            audio.seq = 2; audio.firstFrame = 240;
            guest.send (port, audio, bytes.data()); guest.send (port, audio, bytes.data());
            expect (until ([&] { return host.trace->rawSize > 0; }));
            // Record in both directions. The guest cancels its own subscription
            // on the intermediate roster, whose ACK is overtaken by the next roster.
            const auto guestRequest = [&] (c::RawCommand command, c::Revision revision)
            {
                ctrl.rosterRevision = revision;
                c::RawControl request { command, 0, {}, 2, 1, 1, command == c::RawCommand::query ? 0u : 1u, 0, 22 };
                writeRawControl (info.data(), info.size(), request);
                guest.send (port, ctrl, info.data());
            };
            guestRequest (c::RawCommand::query, r.revision);
            guestRequest (c::RawCommand::start, r.revision);
            expect (until ([&] { return host.audio.rawTicket() != 0; }));
            auto joined = room ({ 1, 2, 3 }); joined.revision = 2;
            joined.members[2].state = c::ConnectionState::connecting;
            host.transport.updateRoster (joined);
            expect (guest.v2 (c::Kind::roster, h, 2000, joined.revision));
            ack.seq = h.seq; ack.rosterRevision = joined.revision;
            ++joined.revision; joined.members[2].state = c::ConnectionState::connected;
            host.transport.updateRoster (joined);
            expect (guest.v2 (c::Kind::roster, h, 2000, joined.revision));
            guest.send (port, ack);
            guestRequest (c::RawCommand::stop, ack.rosterRevision);
            ack.seq = h.seq; ack.rosterRevision = joined.revision; guest.send (port, ack);
            expect (until ([&] { return host.transport.getStats (2).rosterRevision == joined.revision; }));
            // An original-revision packet can still arrive after both changes.
            // Its replay under the new ACK is a duplicate.
            audio.seq = 3; audio.firstFrame = 360; guest.send (port, audio, bytes.data());
            expect (until ([&] { return host.trace->rawSize == 2; }));
            expect (host.audio.rawTicket() == 0);
            audio.rosterRevision = joined.revision; guest.send (port, audio, bytes.data());
            audio.seq = 4; audio.firstFrame = 480; guest.send (port, audio, bytes.data());
            expect (until ([&] { return host.trace->rawSize >= 3; }));
            host.transport.stopPartnerRaw (2, id);
            expect (until ([&] { return host.transport.getRawPeer (2).status == RawStatus::stopped; }));
            audio.seq = 5; audio.firstFrame = 600; guest.send (port, audio, bytes.data());
            guest.send (port, audioHeader (joined, 2, 5), pcm.data());
            expect (until ([&] { return host.trace->size == 1; }));
            expect (host.trace->rawSize == 3 && host.trace->rawRecords[0].h.seq == 2
                    && host.trace->rawRecords[1].h.rosterRevision == r.revision
                    && host.trace->rawRecords[2].h.seq == 4 && ! host.trace->errors);
        }

        beginTest ("time limit matches the web guest's little-endian packet");
        {
            const auto expected = timeLimitPacket();
            std::array<uint8_t, 16> payload {};
            std::array<uint8_t, 64> packet {};
            auto h = control (c::Kind::timeLimit, room ({ 1, 2 }), 1); h.seq = 42;
            h.payloadBytes = (uint16_t) writeTimeLimit (payload.data(), payload.size(),
                { c::TimeLimit::State::running, 0x01020304, 300000, 123456 });
            expect (writePacketV2 (packet.data(), packet.size(), h, payload.data()) == packet.size());
            expect (expected == juce::MemoryBlock (packet.data(), packet.size()));
            const uint8_t* p = nullptr;
            c::TimeLimit limit;
            expect (readPacketV2 (expected.getData(), expected.getSize(), h, p) && readTimeLimit (p, h.payloadBytes, limit));
            expect (h.kind == c::Kind::timeLimit && h.seq == 42 && limit.state == c::TimeLimit::State::running);
            expect (limit.revision == 0x01020304 && limit.totalMs == 300000 && limit.remainingMs == 123456);
            h.origin = h.linkSender = 2;
            expect (! validHeaderV2 (h));
        }

        beginTest ("an unknown host control between audio packets leaves the guest connected with the same roster");
        {
            Node guest (2);
            expect (guest.transport.open (0, true).isEmpty());
            Raw host;
            const auto r = room ({ 1, 2 });
            const int port = guest.transport.getLocalPort();
            guest.start (r, { { 1, 22, { { "127.0.0.1", host.port } } } });
            std::array<uint8_t, 674> data {};
            Header welcome; welcome.kind = Kind::welcome; welcome.session = r.session; welcome.sender = 1;
            welcome.payloadBytes = (uint16_t) writePeerInfo (data.data(), { "host" });
            host.send (port, welcome, data.data());
            auto h = control (c::Kind::offer, r, 1); h.seq = 1;
            h.payloadBytes = (uint16_t) writeOfferV2 (data.data(), data.size(), { 31, 48000, 2, 22 });
            host.send (port, h, data.data());
            c::HeaderV2 ack;
            expect (host.v2 (c::Kind::offerAck, ack));
            h.kind = c::Kind::roster; h.seq = 2;
            h.payloadBytes = (uint16_t) writeRoster (data.data(), data.size(), r);
            host.send (port, h, data.data());
            expect (host.v2 (c::Kind::rosterAck, ack));
            const auto pcm = samples (1);
            host.send (port, audioHeader (r, 1, 0), pcm.data());
            expect (until ([&] { return guest.trace->origins[1] == 1; }));
            auto unknown = timeLimitPacket();
            unknown[5] = 18; // next unknown kind, as 17 was on 0.34.0
            host.send (port, (const uint8_t*) unknown.getData(), unknown.getSize());
            host.send (port, audioHeader (r, 1, 1), pcm.data());
            expect (until ([&] { return guest.trace->origins[1] == 2; }));
            expect (guest.transport.getState() == CollabTransport::State::connected && guest.transport.getStats (1).v2);
            expect (guest.trace->rosterCalls == 1 && guest.trace->revision == 1 && guest.trace->members == 2);
            expectEquals (guest.trace->errors.load(), 0u);
            expectEquals (guest.trace->timeLimitCalls.load(), 0u);

            beginTest ("a duplicate and a late running update cannot restore a cleared limit");
            const auto running = timeLimitPacket();
            host.send (port, (const uint8_t*) running.getData(), running.getSize());
            host.send (port, (const uint8_t*) running.getData(), running.getSize());
            expect (until ([&] { return guest.trace->limitState == c::TimeLimit::State::running; }));
            h.kind = c::Kind::timeLimit; h.seq = 43;
            h.payloadBytes = (uint16_t) writeTimeLimit (data.data(), data.size(), { c::TimeLimit::State::none, 0x01020305 });
            host.send (port, h, data.data());
            host.send (port, (const uint8_t*) running.getData(), running.getSize());
            host.send (port, audioHeader (r, 1, 2), pcm.data());
            expect (until ([&] { return guest.trace->origins[1] == 3; }));
            expectEquals (guest.trace->timeLimitCalls.load(), 2u);
            expect (guest.trace->limitState == c::TimeLimit::State::none);
        }

        beginTest ("native handshake retries, address/origin/revision validation, restart ACK and independent disconnect");
        {
            Node host (1), b (2);
            expect (host.transport.open (0, true).isEmpty()); expect (b.transport.open (0, true).isEmpty());
            Raw raw, stranger; auto r = room ({ 1, 2, 3 });
            host.start (r, { { 2, 22, { b.address() } }, { 3, 33, { { "127.0.0.1", raw.port } } } });
            b.start (r, { { 1, 22, { host.address() } } });
            std::array<uint8_t, 128> info {};
            Header hello; hello.kind = Kind::hello; hello.session = r.session; hello.sender = 3;
            hello.payloadBytes = (uint16_t) writePeerInfo (info.data(), { "raw native", "0.17.0" });
            raw.send (host.transport.getLocalPort(), hello, info.data());
            expect (until ([&]
            {
                const auto bytes = raw.receive(); Header h; const uint8_t* p = nullptr;
                return bytes > 0 && readPacket (raw.data.data(), (size_t) bytes, h, p) && h.kind == Kind::welcome && h.sender == 1;
            }));
            c::HeaderV2 offerHeader;
            expect (raw.v2 (c::Kind::offer, offerHeader));
            OfferV2 offer; expect (readOfferV2 (raw.data.data() + 48, 16, offer));
            expect (offer.peerParticipantId == 3 && offer.connectionGeneration == 33 && offer.capabilities == 31);
            c::HeaderV2 repeated; expect (raw.v2 (c::Kind::offer, repeated));
            expect (repeated.seq == offerHeader.seq && repeated.rosterRevision == offerHeader.rosterRevision);
            const auto initialPcm = samples (3);
            Header beforeUpgrade; beforeUpgrade.session = r.session; beforeUpgrade.sender = 3;
            beforeUpgrade.frames = 120; beforeUpgrade.payloadBytes = 720;
            raw.send (host.transport.getLocalPort(), beforeUpgrade, initialPcm.data());
            expect (until ([&] { return host.trace->origins[3] == 1; }));
            expect (host.transport.getStats (3).state == CollabTransport::State::connected && ! host.transport.getStats (3).v2);
            auto ack = control (c::Kind::offerAck, r, 3); ack.seq = offerHeader.seq; ack.payloadBytes = 16;
            offer.peerParticipantId = 1; std::array<uint8_t, 16> encoded {}; writeOfferV2 (encoded.data(), encoded.size(), offer);
            // Wrong reservation generation cannot advance the negotiation.
            auto wrong = offer; ++wrong.connectionGeneration; std::array<uint8_t, 16> wrongBytes {};
            writeOfferV2 (wrongBytes.data(), wrongBytes.size(), wrong); raw.send (host.transport.getLocalPort(), ack, wrongBytes.data());
            expect (raw.v2 (c::Kind::offer, repeated));
            raw.send (host.transport.getLocalPort(), ack, encoded.data());
            c::HeaderV2 rosterHeader; expect (raw.v2 (c::Kind::roster, rosterHeader));
            expect (raw.v2 (c::Kind::roster, repeated));
            expect (repeated.seq == rosterHeader.seq && repeated.rosterRevision == rosterHeader.rosterRevision);
            expect (raw.queries == 0 && raw.rawAudio == 0);
            auto rosterAck = control (c::Kind::rosterAck, r, 3); rosterAck.seq = rosterHeader.seq;
            raw.send (host.transport.getLocalPort(), rosterAck);
            expect (until ([&] { return host.transport.getStats (3).v2 && host.transport.getStats (2).v2; }));
            // Participant 3 only implements the old v2 kinds. It ignores raw queries.
            expect (until ([&]
            {
                while (raw.receive() > 0) {}
                return host.transport.getRawPeer (3).support == RawStatus::noResponse
                    && b.transport.getRawPeer (3).support == RawStatus::noResponse;
            }));
            expect (host.transport.getRawPeer (2).support == RawStatus::available && host.transport.getStats (3).v2);
            const auto probes = raw.queries;
            expect (probes >= 5 && probes <= 10 && raw.rawAudio == 0);
            host.push();
            expect (raw.v2 (c::Kind::audio, repeated) && raw.queries == probes);
            auto pcm = samples (3); auto sound = audioHeader (r, 3, 60);
            // A participant cannot claim another origin or use a new source port.
            auto forged = sound; forged.origin = 2; raw.send (host.transport.getLocalPort(), forged, pcm.data());
            stranger.send (host.transport.getLocalPort(), sound, pcm.data());
            forged = sound; ++forged.session; raw.send (host.transport.getLocalPort(), forged, pcm.data());
            forged = sound; forged.rosterRevision = 2; raw.send (host.transport.getLocalPort(), forged, pcm.data());
            forged = sound; forged.streamEpoch = 2; raw.send (host.transport.getLocalPort(), forged, pcm.data());
            forged = sound; forged.flags = c::Flags::monoPcm16; forged.payloadBytes = 240;
            raw.send (host.transport.getLocalPort(), forged, pcm.data());
            // Participants also reject relays from anywhere except their bound host.
            forged = sound; forged.linkSender = 1; stranger.send (b.transport.getLocalPort(), forged, pcm.data());
            raw.send (host.transport.getLocalPort(), sound, pcm.data());
            expect (until ([&] { return host.trace->origins[3] == 2 && b.trace->origins[3] == 1; }));
            expectEquals (host.trace->origins[2].load(), 0u);
            Header old; old.session = r.session; old.sender = 3; old.seq = 61; old.firstFrame = 7320; old.frames = 120; old.payloadBytes = 720;
            raw.send (host.transport.getLocalPort(), old, pcm.data()); // no v1 after initial v2 activation

            auto restart = control (c::Kind::streamRestart, r, 3); restart.streamEpoch = 2; restart.seq = 900; restart.payloadBytes = 12;
            StreamRestartV2 settings { 44100, 2000, 4000 }; std::array<uint8_t, 12> settingBytes {};
            writeStreamRestartV2 (settingBytes.data(), settingBytes.size(), settings);
            raw.send (host.transport.getLocalPort(), restart, settingBytes.data());
            expect (raw.v2 (c::Kind::roster, rosterHeader, 2000, 2)); expectEquals (rosterHeader.rosterRevision, 2u);
            expect (until ([&] { return b.trace->revision == 2; }));
            raw.send (host.transport.getLocalPort(), restart, settingBytes.data());
            expect (raw.v2 (c::Kind::roster, repeated, 2000, 2)); expectEquals (repeated.rosterRevision, 2u); expectEquals (repeated.seq, rosterHeader.seq);
            sound.streamEpoch = 2; sound.seq = 0; sound.firstFrame = 0; sound.rosterRevision = 2;
            raw.send (host.transport.getLocalPort(), sound, pcm.data()); // new epoch before ACK is dropped
            const auto before = b.trace->origins[1].load(); pump ({ &host, &b });
            expect (until ([&] { return b.trace->origins[1] >= before + 30; }));
            // The unchanged host stream keeps the RAW receiver's old ACK revision.
            expect (raw.v2 (c::Kind::audio, repeated)); expectEquals (repeated.rosterRevision, 1u);
            expectEquals (host.trace->origins[3].load(), 2u); expectEquals (b.trace->origins[3].load(), 1u);
            rosterAck.seq = rosterHeader.seq; rosterAck.rosterRevision = rosterHeader.rosterRevision;
            raw.send (host.transport.getLocalPort(), rosterAck);
            expect (until ([&] { return host.transport.getStats (3).rosterRevision == 2; }));
            raw.send (host.transport.getLocalPort(), sound, pcm.data());
            expect (until ([&] { return host.trace->origins[3] == 3 && b.trace->origins[3] == 2; }));
            expect (b.trace->find (3, 0, 2) != nullptr);
            auto stale = audioHeader (r, 3, 62); raw.send (host.transport.getLocalPort(), stale, pcm.data());
            // Earlier revision remains valid for an unchanged origin/epoch.
            auto fromHost = audioHeader (r, 1, 1000); auto hostPcm = samples (1);
            // Stranger's correctly shaped old-revision packet still has the wrong address.
            stranger.send (b.transport.getLocalPort(), fromHost, hostPcm.data());
            raw.close(); // loss of one physical link, no bye
            const auto stillPlaying = b.trace->origins[1].load(); pump ({ &host, &b }, 1150);
            expect (until ([&] { return host.trace->members == 2 && b.trace->members == 2; }));
            expect (host.transport.getState() == CollabTransport::State::connected && b.transport.getState() == CollabTransport::State::connected);
            expectGreaterThan (b.trace->origins[1].load(), stillPlaying + 500);
            expectEquals (host.trace->origins[3].load(), 3u); expectEquals (b.trace->origins[3].load(), 2u);
            expectEquals (host.trace->errors.load() + b.trace->errors.load(), 0u);
        }

        beginTest ("legacy2 with no capabilities retains v1 hello/welcome and 756-byte audio");
        {
            Node host (1); expect (host.transport.open (0, true).isEmpty()); Raw old;
            auto r = room ({ 1, 2 }); r.mode = c::RoomMode::legacy2;
            for (auto& m : r.members) m.capabilities = 0;
            host.transport.configureV2 (1, r, {}, host.trace->callbacks());
            host.transport.startHost (r.session, { "host", "0.17.0" });
            Header hello; hello.kind = Kind::hello; hello.session = r.session; hello.sender = 0x31415926;
            std::array<uint8_t, 128> data {}; hello.payloadBytes = (uint16_t) writePeerInfo (data.data(), { "old", "0.16.0" });
            old.send (host.transport.getLocalPort(), hello, data.data());
            expect (until ([&] { return host.transport.getState() == CollabTransport::State::connected; }));
            bool gotWelcome = false, gotAudio = false, v2 = false, exactAudio = true;
            for (int n = 0; n < 60; ++n)
            {
                host.push(); std::this_thread::sleep_for (std::chrono::milliseconds (3));
                for (int bytes = old.receive(); bytes > 0; bytes = old.receive())
                {
                    v2 |= old.data[4] == 2;
                    Header h; const uint8_t* p = nullptr;
                    if (! readPacket (old.data.data(), (size_t) bytes, h, p)) continue;
                    if (h.kind == Kind::welcome) gotWelcome = true;
                    if (h.kind == Kind::audio) { gotAudio = true; exactAudio &= bytes == 756 && h.flags == 0; }
                }
            }
            expect (gotWelcome && gotAudio && exactAudio && ! v2); expect (! host.transport.getStats().v2);
            const auto pcm = samples (2); Header sound; sound.session = r.session; sound.sender = hello.sender;
            sound.frames = 120; sound.payloadBytes = 720;
            old.send (host.transport.getLocalPort(), sound, pcm.data());
            expect (until ([&] { return host.audio.getStats().received > 0; }));
        }
    }
};
static LiveMixCollabV2Tests liveMixCollabV2Tests;
}
