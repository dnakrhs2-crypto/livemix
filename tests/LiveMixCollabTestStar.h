#pragma once
#include "LiveMixCollabTestHelpers.h"
#include <deque>

namespace gocue::tests::collabtest
{
namespace c = livemix::collab::contracts;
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
