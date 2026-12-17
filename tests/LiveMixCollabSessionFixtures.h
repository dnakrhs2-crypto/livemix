#pragma once
#ifndef NOMINMAX
 #define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include "CollabSession.h"
#include "LiveMixSettings.h"
#include "MixEngine.h"
#include <atomic>
#include <mutex>
#include <deque>
#include <map>
#include <condition_variable>
#include <thread>
#include <chrono>

namespace gocue::livemix::collab
{
struct CollabSessionTestAccess
{
    static CollabTransport& transport (CollabSession& s) { return s.transport; }
    static const CollabSession::Snapshot& current (const CollabSession& s) { return s.snapshot; }
    static const RosterSnapshot& roster (const CollabSession& s) { return s.roster; }
    static contracts::WebConnection webConnection (const CollabSession& s) { return s.webConnection; }
    static PeerInfo localInfo (const CollabSession& s) { return s.localInfo (s.snapshot.myNick); }
    static void heartbeat (CollabSession& s) { s.sendHeartbeat(); }
    static bool heartbeatPending (CollabSession& s) { return s.heartbeatPending; }
    static bool heartbeatStopped (CollabSession& s) { return s.heartbeatStopped; }
    static bool loopbackOnly (CollabSession& s) { return s.options.loopbackOnly; }
    static bool punching (CollabSession& s) { return s.punching; }
    static void renewMappings (CollabSession& s)
    {
        s.lastRenew = juce::Time::getMillisecondCounterHiRes() - s.options.renewIntervalMs;
        s.timerCallback();
    }
    static bool legacyReady (CollabSession& s) { return ! s.switchingTransport && ! s.transportV2 && s.transport.getState() == CollabTransport::State::waiting; }
    /** A guest's time limit packet as its transport hands it over, with the end it works out on arrival. */
    static void receiveTimeLimit (CollabSession& s, const contracts::TimeLimit& limit, double deadline) { s.receiveTimeLimit (limit, deadline); }
};
}

namespace gocue::tests
{
using namespace livemix;
using namespace livemix::collab;
namespace
{
using State = CollabSession::State;
bool until (const std::function<bool()>& done, int timeout = 2500)
{
    const double deadline = juce::Time::getMillisecondCounterHiRes() + timeout;
    do
    {
        if (done()) return true;
        MSG message;
        for (int n = 0; n < 32 && PeekMessageW (&message, nullptr, 0, 0, PM_REMOVE); ++n)
        {
            TranslateMessage (&message); DispatchMessageW (&message);
        }
        juce::Thread::sleep (2);
    } while (juce::Time::getMillisecondCounterHiRes() < deadline);
    return done();
}
juce::var object (std::initializer_list<std::pair<const char*, juce::var>> fields)
{
    auto* value = new juce::DynamicObject();
    for (const auto& field : fields) value->setProperty (field.first, field.second);
    return juce::var (value);
}
CollabRoom::Response response (const juce::var& value) { return { 200, juce::JSON::toString (value, true) }; }
const juce::String sessionHex = "fedcba9876543210", nonceHex = "0123456789abcdef0123456789abcdef";
constexpr uint64_t sessionNumber = 0xfedcba9876543210ULL;
int freePort()
{
    CollabTransport socket;
    socket.open (0, true);
    return socket.getLocalPort();
}
void probe (int port)
{
    Nonce nonce {};
    for (size_t n = 0; n < nonce.size(); ++n) nonce[n] = (uint8_t) nonceHex.substring ((int) n * 2, (int) n * 2 + 2).getHexValue32();
    Header h; h.kind = Kind::probe; h.payloadBytes = 16;
    std::array<uint8_t, maxDatagram> packet;
    const auto bytes = writePacket (packet.data(), packet.size(), h, nonce.data());
    juce::DatagramSocket udp;
    udp.write ("127.0.0.1", port, packet.data(), (int) bytes);
}

struct UpnpState
{
    CollabUpnp::Result result { true, true, "203.0.113.8", "192.168.1.9" };
    std::atomic<int> discovers { 0 }, renewals { 0 }, removals { 0 }, port { 0 };
    std::atomic<bool> ranOnMessageThread { false };
};
class FakeUpnp : public CollabUpnp
{
public:
    explicit FakeUpnp (std::shared_ptr<UpnpState> s) : state (std::move (s)) {}
    Result discover (int port) override
    {
        checkThread(); state->port.store (port); ++state->discovers; return state->result;
    }
    bool renew() override { checkThread(); ++state->renewals; return true; }
    void removeMapping() override { checkThread(); ++state->removals; }
private:
    void checkThread()
    {
        if (juce::MessageManager::getInstance()->isThisTheMessageThread()) state->ranOnMessageThread.store (true);
    }
    std::shared_ptr<UpnpState> state;
};

struct TempDirectory
{
    TempDirectory() { file.createDirectory(); }
    ~TempDirectory() { file.deleteRecursively(); }
    juce::File file = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("LiveMixCollab-" + juce::Uuid().toString());
};

namespace c = livemix::collab::contracts;
class V2Service
{
public:
    std::function<int (int, int)> firstGuestProxy;
    CollabRoom::RequestFunction requests() { return [this] (const auto& request) { return call (request); }; }
    void holdHeartbeats() { std::lock_guard<std::mutex> lock (mutex); holdHeartbeatReplies = true; }
    int heldHeartbeats() { std::lock_guard<std::mutex> lock (mutex); return heldHeartbeatReplies; }
    void releaseHeartbeat() { std::lock_guard<std::mutex> lock (mutex); ++heartbeatPermits; wake.notify_all(); }
    void resumeHeartbeats() { std::lock_guard<std::mutex> lock (mutex); holdHeartbeatReplies = false; wake.notify_all(); }
    juce::String pending (const juce::String& nick)
    {
        std::lock_guard<std::mutex> lock (mutex);
        const auto id = juce::Uuid().toString().removeCharacters ("-");
        auto value = object ({ { "requestId", id }, { "nick", nick }, { "expiresAtMs", juce::Time::currentTimeMillis() + (juce::int64) 60000 } });
        requestsById[id] = value; event (false, "request", value); return id;
    }
    void expire (const juce::String& id)
    {
        std::lock_guard<std::mutex> lock (mutex);
        requestsById.erase (id); event (false, "requestState", object ({ { "requestId", id }, { "state", "expired" } }));
    }
    void remoteSignal (uint32_t generation, const juce::var& value)
    {
        std::lock_guard<std::mutex> lock (mutex);
        event (true, "signal", object ({ { "connectionGeneration", (int) generation }, { "signalId", 1 }, { "from", "web" }, { "signal", value } }));
    }
    void reserveLegacy (int port)
    {
        std::lock_guard<std::mutex> lock (mutex);
        members.push_back ({ nextId++, "Old", "native", port, "connected", 1, true }); ++revision;
    }
    // A room a 0.16 host created through the old create API: it sent no wireRate, so the server reports its 48 kHz default.
    void legacyHost (int port)
    {
        std::lock_guard<std::mutex> lock (mutex);
        members = { { 1, "OldHost", "native", port, "connected", 1, true } }; wireRate = 48000; ++revision;
    }
    int count (const char* suffix)
    {
        std::lock_guard<std::mutex> lock (mutex);
        return (int) std::count_if (calls.begin(), calls.end(), [&] (const auto& item) { return item.first.endsWith (suffix); });
    }
    juce::var last (const char* suffix)
    {
        std::lock_guard<std::mutex> lock (mutex);
        for (auto i = calls.rbegin(); i != calls.rend(); ++i) if (i->first.endsWith (suffix)) return i->second;
        return {};
    }
    bool available = true;
    std::atomic<bool> onMessageThread { false };
private:
    struct Member { int id; juce::String nick, kind; int port; juce::String state; int epoch = 1; bool legacy = false; };
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<Member> members;
    std::vector<std::pair<juce::String, juce::var>> calls;
    std::vector<std::pair<bool, juce::var>> events;
    std::map<juce::String, juce::var> requestsById;
    int nextId = 2, revision = 1, inviteGeneration = 0, eventId = 0, wireRate = 48000;
    bool holdHeartbeatReplies = false;
    int heldHeartbeatReplies = 0, heartbeatPermits = 0;
    juce::var room()
    {
        juce::Array<juce::var> list, reservations, names;
        for (const auto& cap : c::capabilityNames) names.add (cap.name);
        bool legacy = false;
        for (const auto& m : members)
        {
            legacy |= m.legacy;
            juce::Array<juce::var> protocols; protocols.add (m.kind == "web" ? 2 : 1);
            if (m.kind != "web" && ! m.legacy) protocols.add (2);
            list.add (object ({ { "participantId", m.id }, { "kind", m.kind }, { "nick", m.nick },
                { "appVersion", m.legacy ? "0.16.0" : "0.17.0" }, { "protocols", protocols },
                { "capabilities", m.legacy ? juce::Array<juce::var>() : names }, { "connectionGeneration", m.id },
                { "streamEpoch", m.epoch }, { "state", m.state } }));
        }
        return object ({ { "apiVersion", 2 }, { "code", "0842" }, { "session", sessionHex },
            { "roomMode", legacy ? "legacy2" : "v2" }, { "wireRate", wireRate }, { "revision", revision },
            { "capabilities", legacy ? juce::Array<juce::var>() : names }, { "nativeState", available ? "reachable" : "unavailable" },
            { "members", list }, { "reservations", reservations } });
    }
    void event (bool connection, const char* type, const juce::var& value)
    {
        events.push_back ({ connection, object ({ { "id", juce::String (++eventId) }, { "type", type }, { "data", value } }) });
        wake.notify_all();
    }
    CollabRoom::Response call (const CollabRoom::Request& request)
    {
        if (juce::MessageManager::getInstance()->isThisTheMessageThread()) onMessageThread.store (true);
        const auto action = request.url.fromLastOccurrenceOf ("/", false, false);
        const auto body = juce::JSON::parse (request.body);
        if (request.cancellation) request.cancellation->setHandler ([this] { std::lock_guard<std::mutex> lock (mutex); wake.notify_all(); });
        std::unique_lock<std::mutex> lock (mutex);
        calls.push_back ({ request.url, body });
        if (action == "events")
        {
            const bool connection = body.hasProperty ("connectionToken");
            const auto cursor = body["cursor"].toString().getLargeIntValue();
            const auto ready = [&]
            { return std::any_of (events.begin(), events.end(), [&] (const auto& e) { return e.first == connection && e.second["id"].toString().getLargeIntValue() > cursor; }); };
            wake.wait (lock, [&] { return ready() || (request.cancellation && request.cancellation->isCancelled()); });
            if (request.cancellation && request.cancellation->isCancelled()) return {};
            juce::Array<juce::var> result;
            for (const auto& e : events) if (e.first == connection && e.second["id"].toString().getLargeIntValue() > cursor) result.add (e.second);
            return response (object ({ { "apiVersion", 2 }, { "cursor", juce::String (eventId) }, { "events", result } }));
        }
        if (action == "create")
        {
            wireRate = (int) body["wireRate"];
            members = { { 1, body["nick"].toString(), "native", (int) body["port"], "connected" } };
            if (available) probe (members[0].port);
            auto value = room(); auto* o = value.getDynamicObject();
            o->setProperty ("hostToken", nonceHex); o->setProperty ("publicIp", "203.0.113.8"); o->setProperty ("nonce", nonceHex);
            o->setProperty ("participantId", 1); o->setProperty ("connectionGeneration", 1); o->setProperty ("streamEpoch", 1);
            return response (value);
        }
        if (action == "join")
        {
            if (members.size() >= 3) return { 409, "{\"error\":\"full\"}" };
            const int id = nextId++;
            int hostPort = members[0].port, guestPort = (int) body["port"];
            if (id == 2 && firstGuestProxy) guestPort = hostPort = firstGuestProxy (hostPort, guestPort);
            members.push_back ({ id, body["nick"].toString(), "native", guestPort, "connecting" }); ++revision;
            auto value = room(); auto* o = value.getDynamicObject();
            o->setProperty ("hostNick", members[0].nick); o->setProperty ("sameNetwork", true);
            o->setProperty ("candidates", juce::Array<juce::var> { object ({ { "ip", "127.0.0.1" }, { "port", hostPort } }) });
            o->setProperty ("participantId", id); o->setProperty ("connectionGeneration", id); o->setProperty ("streamEpoch", 1);
            return response (value);
        }
        if (action == "heartbeat")
        {
            if (const auto* states = body["memberStates"].getArray())
                for (const auto& state : *states)
                {
                    const int id = (int) state["participantId"];
                    auto m = std::find_if (members.begin(), members.end(), [&] (const auto& p) { return p.id == id; });
                    if (m == members.end()) continue;
                    if (state["state"].toString() == "left") { members.erase (m); ++revision; }
                    else if (m->state != state["state"].toString() || m->epoch != (int) state["streamEpoch"])
                    { m->state = state["state"].toString(); m->epoch = (int) state["streamEpoch"]; ++revision; }
                }
        }
        if (action == "heartbeat" || action == "confirm")
        {
            auto value = room(); auto* o = value.getDynamicObject(); o->setProperty ("ok", true); o->setProperty ("punch", false);
            juce::Array<juce::var> peers;
            for (const auto& m : members) if (m.id != 1 && m.kind == "native")
                peers.add (object ({ { "participantId", m.id }, { "connectionId", juce::String::repeatedString ("1", 32) },
                    { "candidates", juce::Array<juce::var> { object ({ { "ip", "127.0.0.1" }, { "port", m.port } }) } } }));
            o->setProperty ("peers", peers);
            const auto reply = response (value);
            if (action == "heartbeat" && holdHeartbeatReplies)
            {
                // Freeze the response before accept changes the server room; let accept run while held.
                ++heldHeartbeatReplies;
                wake.notify_all();
                wake.wait (lock, [&] { return ! holdHeartbeatReplies || heartbeatPermits > 0; });
                if (heartbeatPermits > 0) --heartbeatPermits;
            }
            return reply;
        }
        if (action == "invite")
        {
            ++inviteGeneration;
            for (const auto& pending : requestsById) event (false, "requestState", object ({ { "requestId", pending.first }, { "state", "invalidated" } }));
            requestsById.clear();
            return response (object ({ { "apiVersion", 2 }, { "inviteGeneration", inviteGeneration },
                { "inviteToken", juce::String::repeatedString (inviteGeneration == 1 ? "a" : "b", 64) }, { "hostNick", members[0].nick } }));
        }
        if (action == "accept")
        {
            // Accept runs on the signaling thread; its preceding room must be captured first.
            if (holdHeartbeatReplies)
                wake.wait (lock, [&] { return ! holdHeartbeatReplies || heldHeartbeatReplies > 0; });
            const auto rid = body["requestId"].toString(); const auto pending = requestsById.find (rid);
            if (pending == requestsById.end()) return { 410, "{\"error\":\"expired\"}" };
            if (members.size() >= 3) return { 409, "{\"error\":\"full\"}" };
            const int id = nextId++; members.push_back ({ id, pending->second["nick"].toString(), "web", 0, "connecting" }); ++revision;
            requestsById.erase (pending);
            return response (object ({ { "apiVersion", 2 }, { "requestId", rid }, { "state", "accepted" }, { "participantId", id },
                { "streamEpoch", 1 }, { "connectionGeneration", id }, { "connectionToken", juce::String::repeatedString ("c", 64) },
                { "reservationExpiresAtMs", juce::Time::currentTimeMillis() + (juce::int64) 15000 }, { "room", room() } }));
        }
        if (action == "reject") requestsById.erase (body["requestId"].toString());
        if (action == "kick" || action == "leave")
        {
            const int generation = (int) body["connectionGeneration"];
            members.erase (std::remove_if (members.begin(), members.end(), [&] (const auto& m) { return m.id == generation; }), members.end()); ++revision;
            event (false, "ended", object ({ { "participantId", generation }, { "connectionGeneration", generation },
                                             { "reason", action == "kick" ? "kicked" : "left" } }));
        }
        return response (object ({ { "apiVersion", 2 }, { "ok", true }, { "signalId", body["signalId"] } }));
    }
};

class FakeWebEndpoint : public CollabSession::WebEndpoint
{
public:
    FakeWebEndpoint() : worker ([this] { run(); }) {}
    ~FakeWebEndpoint() override
    {
        { std::lock_guard<std::mutex> lock (mutex); stopping = true; } wake.notify_all(); worker.join();
    }
    void start (const c::WebConnection& connection, WebGuestTransport::Options options, WebGuestTransport::Callbacks value) override
    {
        { std::lock_guard<std::mutex> lock (mutex); current = connection; callbacks = value; lastOptions = options; }
        ++starts;
        value.onLocalDescription (connection.generation, "offer", "fake-sdp");
        value.onLocalCandidate (connection.generation, "candidate:fake", "0", 0);
        value.onGatheringComplete (connection.generation);
        value.onState (connection.generation, WebGuestTransport::State::open);
    }
    void description (uint32_t, const juce::String&, const juce::String&) override { ++descriptions; }
    void candidate (uint32_t, const juce::String&, const juce::String&, int) override { ++candidates; }
    void endCandidates (uint32_t) override { ++ends; }
    void sendTestAudio (uint32_t callbackGeneration, uint32_t sequence = 0, const float* microphone = nullptr)
    {
        std::lock_guard<std::mutex> lock (mutex);
        c::HeaderV2 h; h.session = current.session; h.origin = h.linkSender = current.guestId;
        h.streamEpoch = current.guestEpoch; h.rosterRevision = lastRoster; h.frames = 120; h.payloadBytes = 240;
        h.seq = sequence; h.firstFrame = sequence * 120;
        h.flags = c::Flags::monoPcm16;
        std::array<float, 120> mono; mono.fill (0.25f); std::array<uint8_t, 240> payload;
        packPcm16 (payload.data(), microphone ? microphone : mono.data(), 120);
        std::vector<uint8_t> packet (288); writePacketV2 (packet.data(), packet.size(), h, payload.data());
        incoming.push_back ({ callbackGeneration, std::move (packet) }); wake.notify_all();
    }
    bool send (uint32_t generation, const uint8_t* data, size_t bytes, bool audio) override
    {
        if (bytes >= 6 && (data[5] == (uint8_t) c::Kind::rawControl || data[5] == (uint8_t) c::Kind::rawAudio)) ++rawPackets;
        if (audio) { ++audioPackets; return true; }
        c::HeaderV2 h; const uint8_t* payload = nullptr;
        if (! readPacketV2 (data, bytes, h, payload)) return false;
        std::lock_guard<std::mutex> lock (mutex);
        if (generation != current.generation) return false;
        if (h.kind == c::Kind::timeLimit)
        {
            c::TimeLimit limit;
            if (! readTimeLimit (payload, h.payloadBytes, limit)) return false;
            limits.push_back (limit);
        }
        if (h.kind == c::Kind::bye && ! limits.empty() && limits.back().state == c::TimeLimit::State::ended)
            byeAfterEnded = true;
        if (h.kind == c::Kind::roster || h.kind == c::Kind::ping)
        {
            const bool ping = h.kind == c::Kind::ping;
            if (! ping) lastRoster = h.rosterRevision;
            h.kind = ping ? c::Kind::pong : c::Kind::rosterAck; h.origin = h.linkSender = current.guestId; h.payloadBytes = ping ? 8 : 0;
            std::vector<uint8_t> packet (1200);
            packet.resize (writePacketV2 (packet.data(), packet.size(), h, ping ? payload : nullptr));
            incoming.push_back ({ generation, std::move (packet) }); wake.notify_all();
        }
        return true;
    }
    void close() override
    {
        std::unique_lock<std::mutex> lock (mutex); current = {}; callbacks = {}; incoming.clear();
        wake.wait (lock, [&] { return ! delivering; }); ++closes;
    }
    std::atomic<int> starts { 0 }, closes { 0 }, descriptions { 0 }, candidates { 0 }, ends { 0 }, audioPackets { 0 };
    std::atomic<int> rawPackets { 0 };
    std::atomic<bool> byeAfterEnded { false };
    std::vector<c::TimeLimit> timeLimits()
    {
        std::lock_guard<std::mutex> lock (mutex); return limits;
    }
    WebGuestTransport::Options getOptions()
    {
        std::lock_guard<std::mutex> lock (mutex); return lastOptions;
    }
private:
    void run()
    {
        std::unique_lock<std::mutex> lock (mutex);
        while (! stopping)
        {
            wake.wait (lock, [&] { return stopping || ! incoming.empty(); });
            if (stopping) break;
            auto packet = std::move (incoming.front()); incoming.pop_front(); auto cb = callbacks.onPacket; delivering = true;
            lock.unlock();
            if (cb) cb (packet.first, packet.second.data(), packet.second.size(),
                (uint64_t) (juce::Time::getMillisecondCounterHiRes() * 1000000.0));
            lock.lock(); delivering = false; wake.notify_all();
        }
    }
    std::mutex mutex;
    std::condition_variable wake;
    c::WebConnection current;
    std::vector<c::TimeLimit> limits;
    uint32_t lastRoster = 0;
    WebGuestTransport::Callbacks callbacks;
    WebGuestTransport::Options lastOptions;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> incoming;
    bool stopping = false, delivering = false;
    std::thread worker;
};

struct V2Fixture
{
    explicit V2Fixture (V2Service& service, int heartbeatMs = 100)
        : settings (directory.file), engine ("Local\\LiveMix.R8.Session." + juce::Uuid().toString())
    {
        engine.prepare (48000, 120); settings.setCollabPort (freePort());
        CollabSession::Options options; options.loopbackOnly = true; options.stunServers.clear();
        options.probeTimeoutMs = 250; options.heartbeatIntervalMs = heartbeatMs; options.punchHeartbeatMs = 100;
        options.webRequest = service.requests(); options.webServer = "http://127.0.0.1:8899"; options.webEndpoint = web;
        options.webUpnpFactory = [state = webUpnp] { return std::make_unique<FakeUpnp> (state); };
        session = std::make_unique<CollabSession> (engine, settings, std::make_unique<CollabRoom> (service.requests(), options.webServer),
            std::make_unique<FakeUpnp> (upnp), options);
    }
    const CollabSession::PersonSnapshot* person (const CollabSession::Snapshot& snapshot, uint32_t id)
    {
        for (const auto& p : snapshot.people) if (p.participantId == id) return &p;
        return nullptr;
    }
    bool people (int n) { return until ([&] { return (int) session->getSnapshot().personCount == n; }); }
    TempDirectory directory;
    LiveMixSettings settings;
    MixEngine engine;
    std::shared_ptr<FakeWebEndpoint> web = std::make_shared<FakeWebEndpoint>();
    std::shared_ptr<UpnpState> upnp = std::make_shared<UpnpState>(), webUpnp = std::make_shared<UpnpState>();
    std::unique_ptr<CollabSession> session;
};
}
}
