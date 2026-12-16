#include "CollabRawControl.h"
#include "LiveMixCollabTestHelpers.h"
#include <deque>

namespace gocue::tests
{
using namespace livemix::collab;
namespace c = livemix::collab::contracts;
namespace
{
using C = c::RawCommand;
struct Star
{
    struct Wire { uint32_t from, to; c::RawControl m; c::Revision revision = 0; };
    std::array<std::unique_ptr<CollabRawControl>, 4> nodes;
    std::array<c::Revision, 4> confirmed {};
    std::deque<Wire> wire;
    uint64_t ms = 0;
    RosterSnapshot roster = collabtest::rosterFor ({ 1, 2, 3 });
    explicit Star (uint8_t hostFeatures = c::rawFeatures)
    {
        for (uint32_t n = 1; n <= 3; ++n)
            nodes[n] = std::make_unique<CollabRawControl> ([this, n] (uint32_t to, const auto& m)
                { wire.push_back ({ n, to, m, confirmed[n == 1 ? to : n] }); }, n == 1 ? hostFeatures : c::rawFeatures);
        install();
    }
    void install()
    {
        for (uint32_t n = 1; n <= 3; ++n)
            if (findMember (roster, n)) nodes[n]->install (roster, n);
    }
    void ack (uint32_t n)
    {
        if (! findMember (roster, n)) return;
        confirmed[n] = roster.revision;
        nodes[1]->acknowledge (n, 10 * n);
        nodes[n]->acknowledge (1, 10 * n);
    }
    void ack() { ack (2); ack (3); }
    void tick (uint64_t t)
    {
        ms = t;
        for (uint32_t n = 1; n <= 3; ++n) nodes[n]->tick (ms);
    }
    void deliver (const Wire& w) { nodes[w.to]->receive (w.from, w.m, ms, w.revision); }
    void drain()
    {
        while (! wire.empty()) { const auto w = wire.front(); wire.pop_front(); deliver (w); }
    }
    void connect() { ack(); tick (0); drain(); tick (0); drain(); }
    RawPeerState peer (unsigned who, uint32_t source)
    {
        for (auto p : nodes[who]->peers()) if (p.participantId == source) return p;
        return {};
    }
    uint64_t start (unsigned who, uint32_t source)
    {
        const auto id = nodes[who]->issueId();
        nodes[who]->request (source, id, ms);
        return id;
    }
    Wire take()
    {
        if (wire.empty()) return { 1, 2, {} };
        const auto w = wire.front(); wire.pop_front(); return w;
    }
};
}
class LiveMixCollabRawSubscriptionTests : public juce::UnitTest
{
public:
    LiveMixCollabRawSubscriptionTests() : UnitTest ("LiveMix Collab raw subscriptions", "LiveMix") {}
    void runTest() override
    {
        beginTest ("reorder grace, repeated NACK, cursor deadline and current end-to-end lease");
        {
            Star s; s.connect();
            const c::RawKey key { 2, s.start (2, 3) };
            s.drain();
            auto& receiver = *s.nodes[2];
            c::RawNack nack;
            expect (receiver.acceptFrame (3, 1, key, 0, 0, 1));
            expect (receiver.acceptFrame (3, 1, key, 12 * 120, 1, 1));
            expect (receiver.acceptFrame (3, 1, key, 120, 4, 1));
            expect (! receiver.nextNack (3, 0, 10, nack));
            expect (receiver.nextNack (3, 0, 32, nack) && nack.firstFrame == 240 && nack.mask == 1023);
            nack.generation = 20;
            expect (s.nodes[1]->acceptNack (2, nack, 32, 1));
            expect (! s.nodes[1]->acceptNack (2, nack, 33, 1));
            expect (! s.nodes[3]->acceptNack (1, nack, 33, 1));
            nack.generation = 30;
            expect (s.nodes[3]->acceptNack (1, nack, 34, 1));
            bool recovered = false;
            expect (receiver.acceptFrame (3, 1, key, 360, 47, 1, &recovered) && recovered);
            expect (! receiver.nextNack (3, 0, 75, nack));
            expect (receiver.nextNack (3, 0, 100, nack) && nack.mask == 1021);
            expect (! receiver.nextNack (3, 12 * 120, 185, nack));
            nack = { key, 3, 2, 30, 240, 1 };
            expect (! s.nodes[3]->acceptNack (1, nack, 185, 1));
            nack.epoch = 1; ++nack.key.requestId;
            expect (! s.nodes[3]->acceptNack (1, nack, 185, 1));
            receiver.stop (3, key.requestId, 200); s.drain();
            nack.key = key;
            expect (! s.nodes[3]->acceptNack (1, nack, 201, 1));
        }
        beginTest ("retries for a long burst do not starve its later packets");
        {
            Star s; s.connect();
            const c::RawKey key { 2, s.start (2, 3) };
            s.drain();
            auto& receiver = *s.nodes[2];
            c::RawNack nack;
            expect (receiver.acceptFrame (3, 1, key, 0, 0, 1));
            expect (receiver.acceptFrame (3, 1, key, 65 * 120, 1, 1));
            for (int i = 0; i < 5; ++i)
                expect (receiver.nextNack (3, 0, 20 + i * 20, nack)
                        && nack.firstFrame == (1 + (i % 4) * 16) * 120 && nack.mask == 0xffff);
        }
        beginTest ("roster ACK gates both links, host relay and per-source support are independent");
        {
            Star s; s.tick (0);
            expect (s.wire.empty());
            s.ack (2);
            s.tick (0); s.drain(); s.tick (0); s.drain();
            expect (s.peer (2, 1).support == RawStatus::available && s.peer (1, 2).support == RawStatus::available);
            expect (s.peer (2, 3).support == RawStatus::checking);
            s.ack(); s.tick (200); s.drain();
            expect (s.peer (2, 3).support == RawStatus::available);
            Star oldHost (c::rawSend | c::rawReceive); oldHost.connect();
            expect (oldHost.peer (2, 1).support == RawStatus::available && oldHost.peer (2, 3).support == RawStatus::hostLegacy);
            Star sendOnly (c::rawRelay | c::rawReceive); sendOnly.connect();
            expect (sendOnly.peer (2, 1).support == RawStatus::legacy && sendOnly.peer (2, 3).support == RawStatus::available);
        }

        beginTest ("five unanswered probes stop, explicit request and revision probe again, web has no packets");
        {
            Star s; s.roster = collabtest::rosterFor ({ 1, 2, 3 }, 2, 3); s.install(); s.ack();
            for (uint64_t t = 0; t <= 5000; t += 100) s.nodes[1]->tick (t);
            expect (s.wire.size() == 5 && std::all_of (s.wire.begin(), s.wire.end(), [] (const auto& w)
                { return w.to == 2 && w.m.command == C::query; }));
            expect (s.peer (1, 2).support == RawStatus::noResponse && s.peer (1, 3).support == RawStatus::web);
            s.ms = 5000; s.wire.clear(); s.start (1, 3);
            expect (s.wire.empty() && s.peer (1, 3).status == RawStatus::web);
            s.start (1, 2); expect (s.wire.size() == 1);
            for (uint64_t t = 5200; t <= 6200; t += 200) s.nodes[1]->tick (t);
            expect (s.wire.size() == 5 && s.peer (1, 2).status == RawStatus::noResponse);
            ++s.roster.revision; s.install(); s.ack(); s.nodes[1]->tick (6300);
            expect (s.wire.size() == 6);
        }

        beginTest ("an old host that drops every raw message: a guest's other guest asks the host to update");
        {
            Star s; s.ack();
            const auto run = [&s] (uint64_t from, uint64_t to)
            {
                for (uint64_t t = from; t <= to; t += 100)
                {
                    s.ms = t;
                    for (uint32_t n : { 2u, 3u }) s.nodes[n]->tick (t);   // the old host sends nothing of its own
                    for (const auto& w : s.wire) if (w.to != 1) return false;   // and every guest message goes to it
                    s.wire.clear();
                }
                return true;
            };
            expect (run (0, 3000));
            expect (s.peer (2, 3).support == RawStatus::hostLegacy && s.peer (3, 2).support == RawStatus::hostLegacy);
            expect (s.peer (2, 1).support == RawStatus::noResponse);   // the host's own line: the host is named
            s.start (2, 3);
            expect (s.peer (2, 3).support == RawStatus::checking);   // an explicit ● asks the host again
            expect (run (3000, 6000));
            expect (s.peer (2, 3).support == RawStatus::hostLegacy && s.peer (2, 3).status == RawStatus::hostLegacy);
        }

        beginTest ("lost start, started, renew, renewed, stop and stopped retry without duplicating leases");
        {
            Star s; s.connect(); const auto id = s.start (1, 3);
            expect (s.take().m.command == C::start);
            s.tick (199); expect (s.wire.empty());
            s.tick (200); const auto start = s.take(); s.deliver (start);
            expect (s.take().m.command == C::started && s.peer (1, 3).status == RawStatus::requesting);
            s.tick (400); s.drain();
            expect (s.peer (1, 3).status == RawStatus::approved);
            s.tick (899); expect (s.wire.empty());
            s.tick (900); const auto renew = s.take();
            expect (renew.m.command == C::renew && renew.m.renewalSeq == 1);
            s.tick (1100); s.deliver (s.take());
            expect (s.take().m.command == C::renewed);
            s.tick (1300); s.drain();
            s.tick (1400); const auto newer = s.take(); expect (newer.m.renewalSeq == 2);
            s.deliver (newer); s.drain(); s.deliver (renew); expect (s.wire.empty());
            s.nodes[1]->stop (3, id, 1500);
            expect (! s.nodes[1]->authorized (3, 1, { 1, id }, 1500) && s.take().m.command == C::stop);
            s.tick (1700); const auto stop = s.take(); s.deliver (stop); expect (s.take().m.command == C::stopped);
            s.tick (1900); s.drain(); s.tick (2100); expect (s.wire.empty());
            s.deliver (start);
            const auto reject = s.take(); expect (reject.m.command == C::rejected && reject.m.reason == c::RawReason::ended);
            expect (s.nodes[3]->outgoing (2100) == c::RawKeys {});
            const auto latest = s.start (1, 3); s.drain(); s.deliver (stop); s.drain();
            expect (latest > id && s.nodes[3]->outgoing (2100)[0].requestId == latest);
        }

        beginTest ("stop before start reaches the relay first, old generation and forged requester are refused");
        {
            Star s; s.connect(); const auto id = s.start (2, 3); const auto start = s.take();
            auto forged = start; forged.m.requesterId = 1; s.deliver (forged);
            forged = start; ++forged.m.connectionGeneration; s.deliver (forged);
            forged = start; ++forged.m.sourceEpoch; s.deliver (forged);
            expect (s.wire.empty());
            s.nodes[2]->stop (3, id, 5); s.drain(); s.deliver (start);
            expect (s.take().m.command == C::rejected && s.nodes[3]->outgoing (5) == c::RawKeys {});
            s.nodes[3]->receive (1, { C::start, 0, {}, 2, 3, 1, id, 0, 30 }, 10, 1);
            expect (s.take().m.command == C::rejected && s.nodes[3]->outgoing (10) == c::RawKeys {});
        }

        beginTest ("rejection reason is preserved and lost stop acknowledgements have a two-second bound");
        {
            Star s; s.connect(); const auto id = s.start (2, 3);
            auto rejection = s.take().m;
            rejection.command = C::rejected; rejection.reason = c::RawReason::relayUnavailable;
            s.nodes[2]->receive (1, rejection, 0, 1);
            expect (s.peer (2, 3).status == RawStatus::rejected && s.peer (2, 3).reason == c::RawReason::relayUnavailable);
            const auto next = s.start (2, 3); s.drain();
            expect (next > id && s.peer (2, 3).status == RawStatus::approved);
            s.nodes[2]->receive (1, rejection, 1, 1);
            expect (s.peer (2, 3).status == RawStatus::approved);
            s.nodes[2]->stop (3, next, 10);
            for (uint64_t t = 210; t <= 4010; t += 200) s.nodes[2]->tick (t);
            expect (s.wire.size() == 10 && std::all_of (s.wire.begin(), s.wire.end(), [] (const auto& w) { return w.m.command == C::stop; }));
            expect (s.nodes[3]->outgoing (2000) == c::RawKeys {});
        }

        beginTest ("six simultaneous subscriptions, then one guest leaves while the other two continue");
        {
            Star s; s.connect();
            for (unsigned n = 1; n <= 3; ++n)
                for (unsigned source = 1; source <= 3; ++source) if (n != source) s.start (n, source);
            s.drain();
            for (uint64_t t = 500; t <= 3500; t += 500) { s.tick (t); s.drain(); }
            for (unsigned n = 1; n <= 3; ++n)
            {
                const auto keys = s.nodes[n]->outgoing (3500);
                expect (keys[0].requestId && keys[1].requestId && keys[0].requesterId < keys[1].requesterId);
            }
            const auto hostKey = s.nodes[1]->outgoing (3500)[1];
            const auto guestKey = s.nodes[3]->outgoing (3500)[0];
            const auto departed = s.nodes[3]->outgoing (3500)[1];
            s.nodes[1]->disconnect (2); s.nodes[2]->close(); s.wire.clear();
            s.roster = collabtest::rosterFor ({ 1, 3 }, 2); s.install();
            expect (s.nodes[1]->outgoing (3500) == c::RawKeys { hostKey });
            expect (s.nodes[3]->outgoing (3500) == c::RawKeys { guestKey });
            expect (! s.nodes[1]->authorized (3, 1, departed, 3500) && s.nodes[2]->outgoing (3500) == c::RawKeys {});
            expect (s.nodes[3]->acceptFrame (1, 1, hostKey, 120, 3500, 1));
            expect (s.nodes[1]->acceptFrame (3, 1, guestKey, 120, 3500, 1));
            s.ack(); s.tick (4000); s.drain();
            expect (s.nodes[3]->outgoing (4000)[0].requesterId == 1 && s.nodes[1]->outgoing (4000)[0].requesterId == 3);
            expect (s.peer (3, 2).status == RawStatus::left && s.peer (1, 2).status == RawStatus::left);
        }

        beginTest ("connecting then connected before ACK: only the original pair can exchange raw");
        {
            Star s; s.roster = collabtest::rosterFor ({ 1, 2 }); s.install(); s.connect();
            const c::RawKey host { 2, s.start (2, 1) }, guest { 1, s.start (1, 2) };
            s.drain();
            s.roster = collabtest::rosterFor ({ 1, 2, 3 }, 2);
            s.roster.members[2].state = c::ConnectionState::connecting; s.install();
            ++s.roster.revision; s.roster.members[2].state = c::ConnectionState::connected; s.install();
            const c::RawKey third { 1, s.start (1, 3) };
            const c::RawKey newcomer { 3, s.start (3, 1) };
            s.tick (500); s.drain();
            expect (s.nodes[1]->outgoing (500) == c::RawKeys { host } && s.nodes[2]->outgoing (500) == c::RawKeys { guest });
            expect (s.nodes[3]->outgoing (500) == c::RawKeys {} && ! s.nodes[3]->authorized (1, 1, newcomer, 500));
            expect (s.nodes[2]->acceptFrame (1, 1, host, 0, 500, 1) && s.nodes[1]->acceptFrame (2, 1, guest, 0, 500, 2));
            expect (! s.nodes[2]->acceptFrame (1, 1, host, 120, 500, 4));
            s.ack (2); s.tick (1000); s.drain();
            expect (s.nodes[3]->outgoing (1000) == c::RawKeys {} && s.nodes[1]->outgoing (1000) == c::RawKeys { host });
            s.ack (3); s.tick (1500); s.drain(); s.tick (1500); s.drain();
            expect (s.nodes[3]->outgoing (1500) == c::RawKeys { third } && s.nodes[1]->outgoing (1500)[1] == newcomer);
            expect (! s.nodes[1]->acceptFrame (3, 1, third, 120, 1500, 2));
            expect (s.nodes[1]->acceptFrame (3, 1, third, 120, 1500, 3));

            ++s.roster.revision; ++s.roster.members[2].streamEpoch; s.install();
            s.tick (2000); s.drain();
            expect (s.nodes[3]->outgoing (2000) == c::RawKeys {} && ! s.nodes[1]->authorized (3, 1, third, 2000));
            expect (s.nodes[1]->acceptFrame (2, 1, guest, 120, 2000, 2) && s.nodes[2]->acceptFrame (1, 1, host, 120, 2000, 2));
            s.nodes[2]->stop (1, host.requestId, 2000); s.drain();
            expect (s.nodes[1]->outgoing (2000) == c::RawKeys { newcomer });
            const c::RawKey next { 2, s.start (2, 1) }; s.drain();
            expect (s.nodes[1]->outgoing (2000) == c::RawKeys { newcomer });
            s.ack(); s.tick (2500); s.drain(); s.tick (2500); s.drain();
            expect (s.nodes[1]->outgoing (2500)[0] == next);
            expect (! s.nodes[2]->acceptFrame (1, 1, next, 240, 2500, 3));
            expect (s.nodes[2]->acceptFrame (1, 1, next, 240, 2500, 4));
            expect (s.nodes[3]->outgoing (2500)[0].requestId > third.requestId);

            const auto restarted = s.nodes[3]->outgoing (2500)[0];
            s.nodes[3]->close(); ++s.roster.revision; s.roster.memberCount = 2; s.install();
            expect (s.nodes[1]->outgoing (2500) == c::RawKeys { next });
            expect (! s.nodes[1]->acceptFrame (3, 2, restarted, 240, 2500, 4));
        }

        beginTest ("a host device restart keeps the guest relay renewing across different link revisions");
        {
            Star s; s.connect();
            const c::RawKey key { 2, s.start (2, 3) };
            s.drain();
            ++s.roster.revision; ++s.roster.members[0].streamEpoch; s.install();
            s.ack (3);
            ++s.roster.revision; s.roster.members[0].inputLatencyUs += 1000; s.install();
            s.ack (3);
            for (uint64_t t = 500; t <= 3000; t += 500)
            {
                s.tick (t); s.drain();
                expect (s.nodes[3]->outgoing (t) == c::RawKeys { key });
                expect (s.nodes[1]->acceptFrame (3, 1, key, t * 48, t, 3));
                expect (s.nodes[2]->acceptFrame (3, 1, key, t * 48, t, 1));
            }
            s.ack (2);
            expect (! s.nodes[2]->acceptFrame (3, 1, key, 3000 * 48, 3000, 2));
            expect (s.nodes[2]->acceptFrame (3, 1, key, 3000 * 48 + 120, 3000, 1));
            s.nodes[1]->acknowledge (2, 21);
            expect (! s.nodes[1]->authorized (3, 1, key, 3000));
            expect (s.nodes[3]->outgoing (5000) == c::RawKeys {});
        }

        beginTest ("relay requires real started, duplicates and audio cannot keep a dead request alive");
        {
            Star s; s.connect(); const auto id = s.start (2, 3);
            const c::RawKey key { 2, id };
            const auto start = s.take(); s.deliver (start);
            expect (! s.nodes[1]->authorized (3, 1, key, 0));
            s.drain(); expect (s.nodes[1]->authorized (3, 1, key, 0));
            s.tick (500); const auto renew = s.take(); s.deliver (renew); s.drain();
            s.ms = 2400; s.deliver (start); s.deliver (renew); s.drain();
            expect (s.nodes[1]->acceptFrame (3, 1, key, 120, 2499, 1));
            expect (! s.nodes[1]->acceptFrame (3, 1, key, 120, 2499, 1));
            expect (s.nodes[1]->acceptFrame (3, 1, key, 0, 2499, 1));
            expect (s.nodes[1]->acceptFrame (3, 1, key, 300 * 120, 2499, 1));
            expect (s.nodes[1]->acceptFrame (3, 1, key, 60 * 120, 2499, 1), "600 ms late is still useful");
            expect (! s.nodes[1]->acceptFrame (3, 1, key, 60 * 120, 2499, 1));
            expect (! s.nodes[1]->acceptFrame (3, 1, { 2, id + 1 }, 240, 2499, 1));
            expect (s.nodes[3]->outgoing (2499)[0] == key);
            for (unsigned n : { 1u, 3u })
            {
                s.nodes[n]->tick (2500);
                expect (! s.nodes[n]->authorized (3, 1, key, 2500));
            }
            s.ms = 2600; s.deliver (renew); s.drain(); s.deliver (start); s.drain();
            expect (s.nodes[3]->outgoing (2600) == c::RawKeys {});
        }

        beginTest ("two requesters share a source, stop independently, device epoch gets a new id, host loss clears both");
        {
            Star s; s.connect(); const auto b = s.start (2, 3); const auto a = s.start (1, 3); s.drain();
            const auto keys = s.nodes[3]->outgoing (0);
            expect (keys[0] == c::RawKey { 1, a } && keys[1] == c::RawKey { 2, b });
            s.nodes[1]->stop (3, a, 0); s.drain();
            expect (s.nodes[3]->outgoing (0)[0] == keys[1] && ! s.nodes[3]->outgoing (0)[1].requestId);
            ++s.roster.revision; ++s.roster.members[2].streamEpoch; s.install();
            expect (s.nodes[3]->outgoing (0) == c::RawKeys {});
            s.ack(); s.tick (1); s.drain(); s.tick (2); s.drain();
            const auto renewed = s.peer (2, 3);
            expect (renewed.handle == b && renewed.requestId > b && renewed.status == RawStatus::approved);
            expect (! s.nodes[1]->authorized (3, 1, keys[1], 2));
            expect (s.nodes[3]->outgoing (2)[0].requestId == renewed.requestId);
            s.nodes[3]->disconnect (1); expect (s.nodes[3]->outgoing (2) == c::RawKeys {});
            s.nodes[2]->close(); expect (s.peer (2, 3).support == RawStatus::left);
            s.roster = collabtest::rosterFor ({ 1, 3 }, 3); s.install();
            expect (! s.nodes[1]->authorized (3, 2, { 2, renewed.requestId }, 2));
        }
    }
};
static LiveMixCollabRawSubscriptionTests liveMixCollabRawSubscriptionTests;
}
