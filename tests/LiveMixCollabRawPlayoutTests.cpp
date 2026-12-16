#include "LiveMixCollabTestHelpers.h"
#include "reference/CollabPlayoutW1a.h"
#include <cstring>
#include <type_traits>

namespace gocue::tests
{
using namespace collabtest;
namespace c = livemix::collab::contracts;
static_assert (! std::is_convertible_v<c::AudioSourceView, c::PartnerRawBlock>);
static_assert (! std::is_constructible_v<c::PartnerRawBlock, c::AudioSourceView>);
}

namespace gocue::tests
{
namespace
{
constexpr uint64_t roomId = 0xfedcba9876543210ULL;
c::HeaderV2 headerFor (uint64_t number, bool raw, uint32_t epoch = 1, uint32_t origin = 2)
{
    c::HeaderV2 h;
    h.kind = raw ? c::Kind::rawAudio : c::Kind::audio;
    h.session = roomId; h.origin = origin; h.linkSender = origin;
    h.seq = (uint32_t) number; h.firstFrame = number * framesPerPacket;
    h.streamEpoch = epoch; h.rosterRevision = 1;
    h.flags = c::Flags::stereoPcm24; h.frames = framesPerPacket;
    h.payloadBytes = raw ? (uint16_t) c::rawAudioBytes : audioBytes;
    return h;
}
void approve (CollabAudio& audio, uint64_t handle, uint64_t wire, uint32_t epoch = 1, uint32_t origin = 2)
{
    CollabRawControl::Peers peers {};
    peers[0] = { origin, epoch, RawStatus::available, RawStatus::approved, c::RawReason::none, handle, wire };
    audio.setRawApprovals (peers);
}
void sendRaw (CollabAudio& audio, const Packet& p, uint64_t wire, uint32_t epoch = 1, uint32_t origin = 2)
{
    audio.receiveRaw (headerFor (p.header.firstFrame / framesPerPacket, true, epoch, origin),
                      { { c::RawKey { 1, wire } }, p.payload.data() });
}
bool sameOrdinary (const CollabPlayout::Stats& a, const CollabPlayoutW1a::Stats& b)
{
    return (int) a.state == (int) b.state && a.targetMs == b.targetMs && a.fillMs == b.fillMs
        && a.correctionPpm == b.correctionPpm && a.lossPercent10s == b.lossPercent10s
        && a.received == b.received && a.lost == b.lost && a.late == b.late && a.underruns == b.underruns;
}
bool identical (const float* a, const float* b, int n)
{
    return a && b && std::memcmp (a, b, sizeof (float) * (size_t) n) == 0;
}
bool silence (const c::PartnerRawBlock& b)
{
    for (int i = 0; i < b.frames; ++i)
        if (b.left[i] != 0 || b.right[i] != 0) return false;
    return true;
}
struct ClockResult
{
    bool ordinary = true, aligned = true, controls = true, receiving = false;
    uint64_t audible = 0;
    double maxErrorMs = 0, maxWaveMs = 0, maxTracking = 0;
};
ClockResult runClock (int roomRate, int deviceRate, int block, int skew, int seconds, bool toggle = false, bool jitter = false)
{
    CollabPlayoutW1a old;
    CollabPlayout play;
    std::unique_ptr<CollabRawPlayout> raw;
    const int prepared = block == 0 ? 120 : block;
    play.prepare (deviceRate, prepared, roomRate);
    old.prepare (deviceRate, prepared, roomRate);
    uint64_t request = 10;
    ClockResult result;
    std::array<float, 2048> left, right, oldLeft, oldRight, rawLeft, rawRight;
    const double period = 120.0 / (roomRate * (1.0 + skew * 1.0e-6));
    uint64_t next = 0;
    // Vary both channels from packet to packet. Repeated DC cannot detect a slip.
    std::array<Packet, 37> signal;
    for (size_t i = 0; i < signal.size(); ++i) signal[i] = tone (i, 0.4f, 317.0, true, roomRate);
    // A quadrature signal permits a second measurement from actual output
    // samples, including both filters and the fractional-block delay.
    std::vector<std::array<float, 2>> heard (jitter ? deviceRate : 0);
    const auto cycle = (double) signal.size() * framesPerPacket;
    if (jitter)
        for (size_t i = 0; i < signal.size(); ++i)
        {
            std::array<float, 120> x, y;
            for (int j = 0; j < 120; ++j)
            {
                const auto phase = juce::MathConstants<double>::twoPi * (i * 120 + j) / cycle;
                x[j] = (float) std::cos (phase) * 0.4f;
                y[j] = (float) std::sin (phase) * 0.4f;
            }
            packPcm24 (signal[i].payload.data(), x.data(), y.data(), 120);
        }
    int callback = 0;
    constexpr int sizes[] { 17, 119, 121, 257, 32, 128 };
    for (int frame = 0; frame < seconds * deviceRate;)
    {
        const int n = block == 0 ? sizes[callback++ % 6] : block;
        const bool active = ! toggle || (frame / (deviceRate / 2)) % 2 == 1;
        if (active && ! raw)
        {
            raw = std::make_unique<CollabRawPlayout> (2, 1, false, ++request);
            raw->prepare (deviceRate, std::max (257, prepared), roomRate);
            raw->approve (request);
        }
        if (! active) raw.reset();
        const auto arrival = [&] { return next * period + (jitter ? (next * 71 % 101) * 0.000019 : 0.0); };
        while (arrival() <= (double) frame / deviceRate + 1.0e-10)
        {
            const auto& p = signal[(size_t) (next % signal.size())];
            const auto ns = (uint64_t) (arrival() * 1.0e9);
            const auto h = headerFor (next, false);
            result.controls &= play.pushV2 (h, p.payload.data(), ns) == old.pushV2 (h, p.payload.data(), ns);
            if (raw) raw->push (headerFor (next, true), p.payload.data(), request);
            ++next;
        }
        old.pull (oldLeft.data(), oldRight.data(), n);
        play.pull (left.data(), right.data(), n);
        const auto view = raw ? raw->pull (play.clock(), rawLeft.data(), rawRight.data(), n) : c::PartnerRawBlock {};
        result.ordinary &= identical (left.data(), oldLeft.data(), n) && identical (right.data(), oldRight.data(), n);
        result.controls &= sameOrdinary (play.getStats(), old.getStats());
        if (raw)
        {
            const auto stats = raw->stats();
            if (frame >= deviceRate * 120) result.maxErrorMs = std::max (result.maxErrorMs, std::abs (stats.alignmentMs));
            result.maxTracking = std::max (result.maxTracking, std::abs (stats.trackingPpm));
            result.aligned &= ! stats.missingFrames && result.maxTracking <= 300 && std::abs (stats.alignmentMs) < 40;
            if (toggle && raw->readPeak() > 0.01f) result.audible += n;
            if (jitter)
                for (int j = 0; j < n; ++j)
                {
                    auto& prior = heard[(frame + j) % deviceRate];
                    if (frame >= 120 * deviceRate && j == n - 1)
                    {
                        const double cross = prior[0] * rawRight[j] - prior[1] * rawLeft[j];
                        const double dot = prior[0] * rawLeft[j] + prior[1] * rawRight[j];
                        result.aligned &= dot > 0.15;
                        result.maxWaveMs = std::max (result.maxWaveMs, std::abs (std::atan2 (cross, dot))
                                                     * cycle * 1000 / (roomRate * juce::MathConstants<double>::twoPi));
                    }
                    prior = { left[j], right[j] };
                }
        }
        if (view.available && view.peak > 0.01f) result.audible += n;
        frame += n;
    }
    result.receiving = raw && raw->stats().playback == RawPlayback::receiving;
    return result;
}

class RawPlayoutTests : public juce::UnitTest
{
public:
    RawPlayoutTests() : UnitTest ("LiveMix Collab raw playout", "LiveMix") {}
    void runTest() override
    {
        constexpr int offsets[] { 0, 100, -100, 500, -500, 1000, -1000 };
        for (int room : { 44100, 48000 })
            for (int device : { 44100, 48000, 96000 })
            {
                beginTest ("independent recording, W1a bit comparison and drift at " + juce::String (room) + " -> " + juce::String (device));
                int index = 0;
                for (int n : { 32, 64, 120, 128, 256, 512, 1024, 2048, 17, 119, 121, 257, 0 })
                {
                    const int ppm = offsets[index++ % 7];
                    const auto r = runClock (room, device, n, ppm, 2);
                    const auto context = "block " + juce::String (n) + ", ppm " + juce::String (ppm);
                    expect (r.ordinary && r.controls, context + " W1a samples and stats");
                    expect (r.aligned, context + " raw position");
                    expect (r.receiving && r.audible > (uint64_t) (device * 0.9), context + " active");
                }
                const auto toggled = runClock (room, device, 257, -500, 3, true);
                expect (toggled.ordinary && toggled.controls && toggled.audible > 0);
            }

        beginTest ("five minutes at +1000 ppm and thirty minutes at -1000 ppm keep continuous recording");
        for (int duration : { 300, 1800 })
        {
            const auto r = runClock (44100, 48000, 257, duration == 300 ? 1000 : -1000, duration);
            expect (r.aligned && r.ordinary && r.controls && r.receiving);
            expect (r.audible > (uint64_t) (duration - 1) * 48000 - 2400);
        }
        lossTests();
        subscriptionTests();
    }
private:
    void lossTests();
    void subscriptionTests();
};
static RawPlayoutTests rawPlayoutTests;

class RecordingClockTests final : public juce::UnitTest
{
public:
    RecordingClockTests() : UnitTest ("LiveMix Collab recording clock", "LiveMix") {}
    void runTest() override
    {
        for (int skew : { -100, 100 })
        {
            beginTest ("ten minutes of packet jitter and device drift at " + juce::String (skew) + " ppm");
            const auto r = runClock (44100, 44100, 1024, skew, 600, false, true);
            logMessage ("post-120s error ms " + juce::String (r.maxErrorMs, 5) + ", PCM ms " + juce::String (r.maxWaveMs, 5)
                        + ", max tracking ppm " + juce::String (r.maxTracking, 4));
            expect (r.aligned && r.ordinary && r.controls && r.receiving && r.maxErrorMs < 2.0 && r.maxWaveMs < 2.0);
            expect (r.audible > 598 * 44100);
        }
        for (int stall : { 40, 240 })
        {
            beginTest ("all packets arrive after " + juce::String (stall * 2.5) + " ms, no cut in recorded ramp");
            CollabAudio audio;
            audio.prepare (48000, 120); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
            audio.setPartnerRaw (2, 1); approve (audio, 1, 1);
            int sent = 0;
            bool ordered = true;
            double previous = 0;
            for (int i = 0; i < 1480; ++i)
            {
                if (i < 500 || i >= 500 + stall)
                    while (sent <= i)
                    {
                        auto p = tone (sent);
                        std::array<float, 120> ramp;
                        for (int j = 0; j < 120; ++j) ramp[j] = (sent * 120 + j) / 262144.0f;
                        packPcm24 (p.payload.data(), ramp.data(), ramp.data(), 120);
                        audio.receiveV2 (headerFor (sent, false), p.payload.data(), i * 2500000ULL);
                        sendRaw (audio, p, 1);
                        ++sent;
                    }
                if (i == 850) audio.rebuffer();
                const auto b = audio.renderSources (120).raw[0];
                if (i >= 450)
                    for (int j = 0; j < 120; ++j)
                    {
                        const double frame = b.left[j] * 262144.0;
                        if (previous) ordered &= std::abs (frame - previous - 1) < 0.04;
                        previous = frame;
                    }
            }
            const auto s = audio.getRawPlayback (2, 1, 1);
            expect (audio.getStats().underruns > 0);
            expect (ordered && previous > 127000 && previous < 130000, "one second behind the device, every frame in order");
            expect (! s.concealedFrames && ! s.silentFrames && ! s.latePackets);
        }
        for (int pause : { 200, 560 })
        {
            beginTest ("sender device clock stops for " + juce::String (pause * 2.5) + " ms, then resumes in the same epoch");
            CollabAudio audio;
            audio.prepare (48000, 120); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
            audio.setPartnerRaw (2, 1); approve (audio, 1, 1);
            double quiet = 0, resumed = 1;
            for (int i = 0, sent = 0; i < 1200 + pause; ++i)
            {
                if (i < 500 || i >= 500 + pause)
                {
                    auto p = tone (sent, i < 500 ? 0.12f : 0.42f);
                    audio.receiveV2 (headerFor (sent, false), p.payload.data(), i * 2500000ULL);
                    sendRaw (audio, p, 1);
                    ++sent;
                }
                const auto b = audio.renderSources (120).raw[0];
                if (i > 960 && i < 890 + pause) quiet = std::max (quiet, (double) b.peak);
                if (i > 930 + pause) resumed = std::min (resumed, (double) b.peak);
            }
            const auto s = audio.getRawPlayback (2, 1, 1);
            expect (quiet == 0 && resumed > 0.4 && s.playback == RawPlayback::receiving);
            expect (s.silentFrames > (uint64_t) (pause - 35) * 120 && s.missingFrames < (uint64_t) (pause + 15) * 120);
        }
    }
};
static RecordingClockTests recordingClockTests;

void RawPlayoutTests::lossTests()
{
    beginTest ("stereo PCM24 matches an isolated raw reader with a loud unrelated plugin on the normal path");
    {
        CollabAudio audio;
        audio.prepare (96000, 257); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
        audio.setPartnerRaw (2, 12); approve (audio, 12, 12);
        CollabAudio reference;
        reference.prepare (96000, 257); reference.applyRoster (rosterFor ({ 1, 2 }), 1);
        reference.setPartnerRaw (2, 12); approve (reference, 12, 12);
        bool equal = true, heard = false;
        uint64_t next = 0;
        for (int block = 0; block < 720; ++block)
        {
            while (next * 240 <= (uint64_t) block * 257)
            {
                auto mic = tone (next, 0.173f, 283, false);
                const auto fx = tone (next, 0.93f, 1721);
                const auto h = headerFor (next, false);
                audio.receiveV2 (h, fx.payload.data(), fx.arrival);
                reference.receiveV2 (h, mic.payload.data(), mic.arrival);
                sendRaw (reference, mic, 12);
                sendRaw (audio, mic, 12);
                mic.payload.fill (0xff); // callback borrow has ended
                ++next;
            }
            const auto sources = audio.renderSources (257);
            const auto& raw = sources.raw[0];
            std::array<uint8_t, 257 * 6> got, wanted;
            const auto other = reference.renderSources (257).raw[0];
            packPcm24 (got.data(), raw.left, raw.right, 257);
            packPcm24 (wanted.data(), other.left, other.right, 257);
            equal &= got == wanted && raw.channels == 2 && raw.frames == 257;
            heard |= raw.peak > 0.15f && std::abs (sources.remote[0].right[100]) > 0.5f;
        }
        expect (equal && heard);
        expect (audio.readRawPeak (2, 12) > 0.15f && audio.readRawPeak (2, 12) == 0);
        expect (audio.readRemoteMeter().left > 0.5f);
    }

    for (int mode : { 1, 2, 3 })
    {
        beginTest (juce::String (mode == 1 ? "ordinary" : mode == 2 ? "raw" : "both")
                   + " dropped for 1, 2, 4, 20 and 100 consecutive packets, independent PLC and recovery");
        for (int length : { 1, 2, 4, 20, 100 })
        {
            CollabAudio audio, isolated;
            CollabPlayoutW1a old; old.prepare (48000, 120);
            for (auto* a : { &audio, &isolated })
            {
                a->prepare (48000, 120); a->applyRoster (rosterFor ({ 1, 2 }), 1);
                a->setPartnerRaw (2, 14); approve (*a, 14, 14);
            }
            bool original = true, clean = true, held = true, muted = false, resumed = false;
            int concealed = 0, silent = 0;
            for (int n = 0; n < 700; ++n)
            {
                const auto h = headerFor (n, false);
                const auto mic = tone (n, 0.25f, 200);
                const auto fx = tone (n, 0.95f, 1333);
                const bool gap = n >= 80 && n < 80 + length;
                if (! gap || ! (mode & 1))
                {
                    audio.receiveV2 (h, fx.payload.data(), fx.arrival);
                    isolated.receiveV2 (h, mic.payload.data(), mic.arrival);
                    old.pushV2 (h, fx.payload.data(), fx.arrival);
                }
                if (! gap || ! (mode & 2))
                {
                    sendRaw (audio, mic, 14); sendRaw (isolated, mic, 14);
                }
                const auto sources = audio.renderSources (120);
                const auto raw = sources.raw[0], other = isolated.renderSources (120).raw[0];
                std::array<float, 120> l, r;
                old.pull (l.data(), r.data(), 120);
                original &= identical (sources.remote[0].left, l.data(), 120) && identical (sources.remote[0].right, r.data(), 120)
                         && sameOrdinary (audio.getStats(), old.getStats());
                clean &= identical (raw.left, other.left, 120) && identical (raw.right, other.right, 120);
                if (n >= 70)
                {
                    held &= audio.getRawPlayback (2, 1, 14).playback == RawPlayback::receiving;
                    concealed += raw.concealedFrames; silent += raw.silentFrames;
                    if (n > 525 && n < 570) muted |= silence (raw) && raw.silentFrames == 120;
                    if (n > 650) resumed |= raw.peak > 0.2f && ! raw.concealedFrames && ! raw.silentFrames;
                }
            }
            const auto s = audio.getRawPlayback (2, 1, 14);
            const auto info = "burst " + juce::String (length);
            expect (original, info + " W1a audio/clock");
            expect (clean && held && resumed, info + " isolated");
            expect (s.concealedFrames == (uint64_t) concealed && s.silentFrames == (uint64_t) silent
                    && s.missingFrames == s.silentFrames + s.concealedFrames, info + " counts");
            if (mode == 2)
            {
                expect (s.missingPackets == (uint64_t) length && s.missingFrames == (uint64_t) length * 120, info);
                expectWithinAbsoluteError (s.longestGapMs, length * 2.5, 0.00001);
                expectWithinAbsoluteError (s.lossPercent, 100.0 * s.missingFrames / (s.missingFrames + s.realFrames), 0.00001);
                expect (concealed == std::min (length * 120, 2880), info + " prediction budget");
            }
            if (length == 100 && (mode & 2)) expect (muted && silent > 0 && concealed > 0, info + " exact zero");
            if (mode == 1) expect (s.missingFrames == 0);
        }
    }

    beginTest ("reordering, duplicates, a late burst and manual rebuffer keep the W1a controller intact");
    {
        CollabAudio audio;
        audio.prepare (48000, 120); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
        audio.setPartnerRaw (2, 8); approve (audio, 8, 8);
        CollabPlayoutW1a old; old.prepare (48000, 120);
        bool original = true, returned = false;
        for (int i = 0; i < 700; ++i)
        {
            if (i == 180)
            {
                expectEquals (audio.getRawPlayback (2, 1, 8).missingPackets, uint64_t (0));
                audio.rebuffer(); old.rebuffer();
            }
            const int n = i ^ 1;
            auto p = tone (n, 0.3f, 440);
            auto h = headerFor (n, false);
            const auto arrival = (uint64_t) i * 2500000;
            audio.receiveV2 (h, p.payload.data(), arrival); old.pushV2 (h, p.payload.data(), arrival);
            if (n < 80 || n >= 92) { sendRaw (audio, p, 8); sendRaw (audio, p, 8); }
            if (i == 115) for (int late = 80; late < 92; ++late) sendRaw (audio, tone (late, 1), 8);
            const auto sources = audio.renderSources (120);
            std::array<float, 120> l, r;
            old.pull (l.data(), r.data(), 120);
            original &= sameOrdinary (audio.getStats(), old.getStats()) && identical (sources.remote[0].left, l.data(), 120);
            if (i > 640) returned |= sources.raw[0].peak > 0.25f;
        }
        const auto s = audio.getRawPlayback (2, 1, 8);
        expect (original && returned);
        expectEquals (s.latePackets, uint64_t (0));
        for (int late = 80; late < 92; ++late) sendRaw (audio, tone (late, 1), 8);
        expectEquals (audio.getRawPlayback (2, 1, 8).latePackets, uint64_t (12));
        expectEquals (old.getStats().lost, uint64_t (1));
        expectEquals (s.missingPackets, uint64_t (0));
    }
}

void RawPlayoutTests::subscriptionTests()
{
    beginTest ("approval and the first twenty ms of actual mic data are separate, silence is real audio");
    {
        CollabAudio audio; audio.prepare (48000, 120); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
        audio.setPartnerRaw (2, 10);
        const auto p = tone (0);
        sendRaw (audio, p, 10);
        expect (audio.getRawPlayback (2, 1, 10).playback == RawPlayback::inactive);
        approve (audio, 10, 11);
        bool isolated = true;
        int consecutive = 0;
        for (int n = 0; n < 540; ++n)
        {
            const auto fx = tone (n, 0.9f, 947);
            receiveTone (audio, 2, n, 0.73f);
            if (n < 60)
            {
                sendRaw (audio, fx, 10);
                sendRaw (audio, fx, 11, 2);
                sendRaw (audio, fx, 11, 1, 3);
                auto h = headerFor (n, true);
                audio.receiveRaw (h, { { c::RawKey { 3, 11 } }, fx.payload.data() });
                h.session++;
                audio.receiveRaw (h, { { c::RawKey { 1, 11 } }, fx.payload.data() });
                audio.receiveRaw (headerFor (n, false), { { c::RawKey { 1, 11 } }, fx.payload.data() });
            }
            else sendRaw (audio, tone (n, 0), 11);
            const auto raw = audio.renderSources (120, [&] (const auto&, const auto& plans)
            {
                if (plans[0] && plans[0]->span.frames) ++consecutive;
                else consecutive = 0;
            }).raw[0];
            const auto s = audio.getRawPlayback (2, 1, 10);
            isolated &= silence (raw) && raw.peak == 0 && raw.handle == 10 && raw.streamEpoch == 1 && raw.participantId == 2;
            if (n < 60) isolated &= ! raw.available;
            isolated &= s.playback == (consecutive >= 8 ? RawPlayback::receiving : RawPlayback::buffering);
        }
        expect (isolated && consecutive > 8);
        const auto s = audio.getRawPlayback (2, 1, 10);
        expect (s.realFrames > 0 && s.concealedFrames == 0);
        audio.setRawApprovals ({});
        expect (! audio.renderSources (120).raw[0].available && audio.getRawPlayback (2, 1, 10).playback == RawPlayback::inactive);
    }

    beginTest ("stop, rearm mid-packet, restart and seat reuse erase previous PCM, PLC and filter history");
    {
        CollabAudio audio; audio.setWireRate (44100); audio.prepare (44100, 119); audio.applyRoster (rosterFor ({ 1, 2 }), 1);
        audio.setPartnerRaw (2, 51); approve (audio, 51, 51);
        for (int n = 0; n < 90; ++n)
        {
            receiveTone (audio, 2, n, 0.8f); sendRaw (audio, tone (n, 0.25f, 220), 51);
            audio.renderSources (119);
        }
        expect (audio.getRawPlayback (2, 1, 51).playback == RawPlayback::receiving && audio.readRawPeak (2, 51) > 0);
        audio.setPartnerRaw (2, 0);
        const auto off = audio.renderSources (119);
        expect (! off.raw[0].available && ! off.raw[0].left && ! off.raw[0].handle);
        audio.setPartnerRaw (2, 52); approve (audio, 52, 52);
        bool clean = true;
        for (int n = 90; n < 170; ++n)
        {
            receiveTone (audio, 2, n, 0.8f);
            sendRaw (audio, tone (n, 0.9f), 51);
            if (n > 110) sendRaw (audio, tone (n, 0), 52);
            const auto raw = audio.renderSources (119).raw[0];
            clean &= silence (raw) && raw.handle == 52 && raw.concealedFrames == 0;
        }
        expect (clean && audio.getRawPlayback (2, 1, 52).playback == RawPlayback::receiving);
        const auto before = audio.getRawPlayback (2, 1, 52);
        auto roster = rosterFor ({ 1, 2 }, 2);
        roster.members[1].streamEpoch = 2;
        audio.applyRoster (roster, 1);
        expect (audio.getRawPlayback (2, 2, 52).playback == RawPlayback::recovering);
        expect (audio.getRawPlayback (2, 1, 52).playback == RawPlayback::inactive);
        approve (audio, 52, 53, 2);
        for (int n = 0; n < 490; ++n)
        {
            auto p = tone (n, 0.72f);
            audio.receiveV2 (headerFor (n, false, 2), p.payload.data(), p.arrival);
            sendRaw (audio, p, 52, 2); sendRaw (audio, p, 53, 1);
            if (n >= 25) sendRaw (audio, tone (n, 0.2f, 333), 53, 2);
            const auto raw = audio.renderSources (119).raw[0];
            clean &= raw.handle == 52 && raw.streamEpoch == 2 && raw.peak < 0.3f;
            if (n < 25) clean &= silence (raw) && audio.getRawPlayback (2, 2, 52).playback == RawPlayback::recovering;
        }
        const auto after = audio.getRawPlayback (2, 2, 52);
        expect (clean && after.playback == RawPlayback::receiving && after.realFrames > before.realFrames && after.epochChanges == 1);
        audio.applyRoster (rosterFor ({ 1, 3 }, 3), 1);
        expect (! audio.renderSources (119).raw[0].available && audio.readRawPeak (2, 52) == 0);
        audio.setPartnerRaw (3, 54); approve (audio, 54, 54, 1, 3);
        for (int n = 0; n < 90; ++n)
        {
            receiveTone (audio, 3, n, 0.8f, false, 3);
            sendRaw (audio, tone (n, 0.7f), 53, 2);
            sendRaw (audio, tone (n, 0), 54, 1, 3);
            const auto raw = audio.renderSources (119).raw[0];
            clean &= silence (raw) && raw.participantId == 3 && raw.handle == 54 && raw.streamEpoch == 1;
        }
        expect (clean && audio.getRawPlayback (3, 1, 54).playback == RawPlayback::receiving);
        expectEquals (audio.getRawPlayback (3, 1, 54).epochChanges, uint64_t (0));
    }

    beginTest ("only armed web microphones tap mono PCM16, including a relayed web guest");
    {
        CollabAudio audio; audio.prepare (48000, 120); audio.applyRoster (rosterFor ({ 1, 2, 3 }, 1, 3), 2);
        CollabPlayoutW1a old (CollabPlayoutW1a::Profile::web); old.prepare (48000, 120);
        expect (! audio.renderSources (120).raw[1].left);
        audio.setPartnerRaw (3, 64);
        bool same = true;
        float maximum = 0;
        for (int i = 0; i < 550; ++i)
        {
            const int n = i ^ 1;
            auto h = headerFor (n, false, 1, 3); h.linkSender = 1;
            h.payloadBytes = c::monoPcm16Bytes; h.flags = c::Flags::monoPcm16;
            std::array<float, 120> l, r;
            for (int j = 0; j < 120; ++j) l[(size_t) j] = (float) std::sin (0.06 * (n * 120 + j)) * 0.25f;
            std::array<uint8_t, c::monoPcm16Bytes> pcm;
            packPcm16 (pcm.data(), l.data(), 120);
            const auto ns = (uint64_t) (i / 8) * 20000000;
            sendRaw (audio, tone (n, 1), 64, 1, 3);
            audio.receiveV2 (h, pcm.data(), ns); old.pushV2 (h, pcm.data(), ns);
            const auto sources = audio.renderSources (120);
            old.pull (l.data(), r.data(), 120);
            const auto& raw = sources.raw[1];
            same &= raw.channels == 1 && raw.left == raw.right && raw.handle == 64 && raw.participantId == 3
                    && identical (sources.remote[1].left, l.data(), 120)
                    && sameOrdinary (audio.getStats (1), old.getStats());
            maximum = std::max (maximum, raw.peak);
        }
        expect (same && maximum > 0.24f && maximum < 0.27f && audio.getRawPlayback (3, 1, 64).playback == RawPlayback::receiving);
        expect (audio.readRawPeak (3, 64) > 0.24f);
        audio.setPartnerRaw (3, 0);
        receiveTone (audio, 3, 550, 0.4f, true);
        expect (! audio.renderSources (120).raw[1].left);
    }
}
}
}
