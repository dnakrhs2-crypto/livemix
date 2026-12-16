#include "CollabProtocol.h"
#include <algorithm>

namespace gocue::tests
{
using namespace livemix::collab;
namespace c = livemix::collab::contracts;
class LiveMixCollabRawProtocolTests : public juce::UnitTest
{
public:
    LiveMixCollabRawProtocolTests() : UnitTest ("LiveMix Collab raw protocol", "LiveMix") {}
    void runTest() override
    {
        using C = c::RawCommand;
        const uint64_t id = 0x1122334455667788ULL;
        beginTest ("32 byte LE control and exact command-specific fields");
        std::array<uint8_t, 32> body {};
        const std::array<uint8_t, 32> expected {{
            1,5,0,0, 2,0,0,0, 3,0,0,0, 4,3,2,1, 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
            8,7,6,5, 12,11,10,9 }};
        c::RawControl m { C::renew, 0, c::RawReason::none, 2, 3, 0x01020304, id, 0x05060708, 0x090a0b0c };
        expect (writeRawControl (body.data(), body.size(), m) == 32 && body == expected);
        c::RawControl decoded;
        expect (readRawControl (body.data(), 32, decoded) && decoded.requestId == id && decoded.renewalSeq == m.renewalSeq
                && decoded.connectionGeneration == m.connectionGeneration && decoded.sourceEpoch == m.sourceEpoch);
        for (int n : { 0, 31, 33 }) expect (! readRawControl (body.data(), (size_t) n, decoded));
        for (int at : { 0, 1, 2, 3, 4, 8, 12, 16, 24, 28 })
        {
            auto bad = body;
            if (at < 4) bad[(size_t) at] = 255;
            else std::fill_n (bad.begin() + at, at == 16 ? 8 : 4, uint8_t {});
            expect (! readRawControl (bad.data(), bad.size(), decoded));
        }
        for (auto cmd : { C::query, C::supports, C::start, C::started, C::renew, C::renewed, C::stop, C::stopped, C::rejected })
        {
            auto x = m; x.command = cmd;
            if (cmd != C::renew && cmd != C::renewed) x.renewalSeq = 0;
            if (cmd == C::query || cmd == C::supports) x.requestId = 0;
            if (cmd == C::supports) x.features = c::rawFeatures;
            if (cmd == C::rejected) x.reason = c::RawReason::ended;
            std::array<uint8_t, 32> encoded;
            expect (writeRawControl (encoded.data(), encoded.size(), x) && readRawControl (encoded.data(), encoded.size(), decoded)
                    && decoded.command == cmd && decoded.features == x.features && decoded.reason == x.reason);
            x.requestId = x.requestId ? 0 : 1;
            expect (! validRawControl (x));
        }
        c::HeaderV2 h; h.kind = c::Kind::rawControl; h.origin = h.linkSender = 2;
        h.session = 7; h.rosterRevision = 8; h.payloadBytes = 32;
        std::array<uint8_t, 1200> packet {};
        c::HeaderV2 header; const uint8_t* payload = nullptr;
        expect (writePacketV2 (packet.data(), packet.size(), h, body.data()) == 80 && packet[5] == 14);
        expect (readPacketV2 (packet.data(), 80, header, payload) && std::equal (body.begin(), body.end(), payload));
        for (int at : { 6, 16, 24, 32, 34, 40, 48 }) { auto d = packet; ++d[(size_t) at]; expect (! readPacketV2 (d.data(), 80, header, payload)); }
        for (int n : { 79, 81 }) expect (! readPacketV2 (packet.data(), (size_t) n, header, payload));

        beginTest ("one native NACK describes up to 16 packets including a wrapping sequence number");
        std::array<uint8_t, c::rawNackBytes> bytes {};
        c::RawNack nack { { 2, id }, 3, 4, 20, (uint64_t) UINT32_MAX * 120, 0x83ff };
        h.kind = c::Kind::rawNack;
        h.payloadBytes = (uint16_t) writeRawNack (bytes.data(), bytes.size(), nack);
        expect (h.payloadBytes == 36 && writePacketV2 (packet.data(), packet.size(), h, bytes.data()) == 84);
        c::RawNack parsed;
        expect (readPacketV2 (packet.data(), 84, header, payload) && readRawNack (payload, 36, parsed)
                && parsed.firstFrame == nack.firstFrame && parsed.mask == nack.mask && parsed.key == nack.key
                && parsed.generation == nack.generation && parsed.epoch == nack.epoch && parsed.source == nack.source);
        for (int at : { 0, 1, 2, 4, 8, 12, 16, 24, 28 })
        {
            auto bad = packet;
            if (at == 16) std::fill_n (bad.begin() + 48 + at, 8, uint8_t {});
            else if (at == 1 || at == 28) ++bad[48 + at];
            else bad[48 + at] = 0;
            expect (! readPacketV2 (bad.data(), 84, header, payload));
        }

        beginTest ("792 byte raw audio, sorted requester keys and exact PCM");
        std::array<uint8_t, 720> pcm;
        for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = (uint8_t) i;
        c::RawAudioView view { { { { 1, id }, { 2, id } } }, pcm.data() };
        std::array<uint8_t, 744> raw;
        expect (writeRawAudio (raw.data(), raw.size(), view) == 744);
        h.kind = c::Kind::rawAudio; h.flags = c::Flags::stereoPcm24; h.origin = h.linkSender = 3;
        h.frames = 120; h.firstFrame = 240; h.seq = 2; h.streamEpoch = 9; h.payloadBytes = 744;
        const std::array<uint8_t, 72> prefix {{
            0x4c,0x4d,0x43,0x42,2,15,1,0, 7,0,0,0,0,0,0,0, 3,0,0,0,2,0,0,0,
            240,0,0,0,0,0,0,0, 120,0,0xe8,2, 3,0,0,0, 9,0,0,0, 8,0,0,0,
            1,0,0,0,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
            2,0,0,0,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11 }};
        expect (writePacketV2 (packet.data(), packet.size(), h, raw.data()) == 792);
        expect (std::equal (prefix.begin(), prefix.end(), packet.begin()) && std::equal (pcm.begin(), pcm.end(), packet.begin() + 72));
        c::RawAudioView unpacked;
        expect (readPacketV2 (packet.data(), 792, header, payload) && readRawAudio (payload, header.payloadBytes, unpacked)
                && unpacked.keys == view.keys && std::equal (pcm.begin(), pcm.end(), unpacked.pcm));
        for (int n : { 48, 768, 791, 793 }) expect (! readPacketV2 (packet.data(), (size_t) n, header, payload));
        for (int at : { 6, 20, 24, 32, 34, 40, 44, 48, 60 })
        {
            auto bad = packet; bad[(size_t) at] = 0;
            expect (! readPacketV2 (bad.data(), 792, header, payload));
        }
        for (int at : { 52, 64 })
        {
            auto bad = packet; std::fill_n (bad.begin() + at, 8, uint8_t {});
            expect (! readPacketV2 (bad.data(), 792, header, payload));
        }
        for (int requester : { 1, 3 })
        {
            auto bad = packet; bad[60] = (uint8_t) requester;
            expect (! readPacketV2 (bad.data(), 792, header, payload));
        }
        std::swap (view.keys[0], view.keys[1]);
        expect (! writeRawAudio (raw.data(), raw.size(), view));
        view.keys[1] = {};
        expect (writeRawAudio (raw.data(), raw.size(), view) == 744 && std::all_of (raw.begin() + 12, raw.begin() + 24, [] (auto b) { return b == 0; }));

        beginTest ("ordinary audio and raw never cross-decode, HTTP and offer remain unchanged");
        packet[5] = 1;
        expect (! readPacketV2 (packet.data(), 792, header, payload));
        h.kind = c::Kind::audio; h.payloadBytes = 720;
        expect (writePacketV2 (packet.data(), packet.size(), h, pcm.data()) == 768);
        expect (! readRawAudio (packet.data() + 48, 720, unpacked));
        packet[5] = 15; expect (! readPacketV2 (packet.data(), 768, header, payload));
        expect (c::capabilityNames.size() == 5 && c::allCapabilities == 31);
        const std::array<uint8_t, 16> offer {{ 31,0,0,0, 0x80,0xbb,0,0, 2,0,0,0, 22,0,0,0 }};
        expect (writeOfferV2 (packet.data(), packet.size(), { 31, 48000, 2, 22 }) == offer.size()
                && std::equal (offer.begin(), offer.end(), packet.begin()));
    }
};
static LiveMixCollabRawProtocolTests liveMixCollabRawProtocolTests;
}
