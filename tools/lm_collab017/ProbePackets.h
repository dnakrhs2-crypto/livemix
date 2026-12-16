#pragma once
#include <winsock2.h>
#include "CollabProtocol.h"

namespace gocue::livemix::collab
{
// Only CollabTransport.cpp in LiveMixCollabProbe sees these typed overloads.
// Forward to the unchanged void* codec, counting each datagram once, even
// when a guest uploads a single packet for two independent subscribers.
void observeProbePacket (const contracts::HeaderV2&, const uint8_t*, bool outgoing);

inline size_t writePacketV2 (uint8_t* out, size_t capacity, const contracts::HeaderV2& h, const uint8_t* payload)
{
    const auto n = writePacketV2 (out, capacity, h, static_cast<const void*> (payload));
    if (n && h.kind == contracts::Kind::rawAudio) observeProbePacket (h, payload, true);
    return n;
}

inline bool readPacketV2 (const uint8_t* data, size_t n, contracts::HeaderV2& h, const uint8_t*& payload)
{
    const bool ok = readPacketV2 (static_cast<const void*> (data), n, h, payload);
    if (ok && h.kind == contracts::Kind::rawAudio) observeProbePacket (h, payload, false);
    return ok;
}
}
