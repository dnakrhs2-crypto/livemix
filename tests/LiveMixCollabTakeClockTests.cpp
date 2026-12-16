#include "LiveMixCollabTestHelpers.h"
#include "LiveMixSettings.h"
#include "MixDocument.h"
#include "livemix017/r5/RecorderChecks.h"
#include "studio/StudioAudio.h"
#include "studio/StudioController.h"

namespace gocue::tests
{
namespace
{
using namespace livemix;
using namespace livemix::collab;
namespace st = livemix::studio;
namespace c = livemix::collab::contracts;

// Only the signalling is local. Feed stamped wire packets to CollabAudio and
// go through MixEngine, Studio's actual take writer and the decoded PCM24 WAV.
struct TakeDirectory final : st::PartnerDirectory
{
    explicit TakeDirectory (CollabAudio& a) : audio (a) {}
    std::vector<st::PartnerPeer> peers() const override
    {
        return { { 2, "Singer", false, true, st::PartnerStatus::readyToArm, 1, 1 } };
    }
    uint64_t request (uint32_t) override
    {
        audio.setPartnerRaw (2, 1);
        CollabRawControl::Peers p {};
        p[0] = { 2, 1, RawStatus::available, RawStatus::approved, c::RawReason::none, 1, 1 };
        audio.setRawApprovals (p);
        return 1;
    }
    void stop (uint32_t, uint64_t) override { audio.setPartnerRaw (2, 0); }
    st::PartnerRequestState state (uint32_t, uint64_t) const override
    {
        return { audio.getRawPlayback (2, 1, 1).playback == RawPlayback::receiving
                     ? st::PartnerStatus::receiving : st::PartnerStatus::buffering, st::PartnerFailure::none, 1 };
    }
    CollabAudio& audio;
};

struct ClockCase
{
    enum Shape { burstLine, roomC, devicePause, packetLoss, skewed, upload, lateArm, forward };
    const char* label;
    int rate, block, seconds;
    Shape shape;
    double interval = 0, burst = 0, pause = 0;
    int skew = 0;
};

class TakeClockTests final : public juce::UnitTest
{
public:
    TakeClockTests() : UnitTest ("LiveMix Collab take clock", "LiveMix") {}
    void runTest() override
    {
        run ({ "repeat48", 48000, 128, 360, ClockCase::burstLine, 60, 0.100 });
        run ({ "repeat44", 44100, 1024, 360, ClockCase::burstLine, 30, 0.100 });
        run ({ "RoomC", 44100, 1024, 600, ClockCase::roomC, 27, 0.120 });
        run ({ "catchup", 48000, 128, 10, ClockCase::burstLine, 5, 0.500 });
        run ({ "forward", 48000, 128, 30, ClockCase::forward });
        run ({ "pause500", 48000, 128, 9, ClockCase::devicePause, 0, 0, 0.5 });
        run ({ "pause1400", 48000, 128, 9, ClockCase::devicePause, 0, 0, 1.4 });
        run ({ "loss2000", 48000, 128, 9, ClockCase::packetLoss, 0, 0, 2.0 });
        run ({ "slow", 44100, 1024, 600, ClockCase::skewed, 0, 0, 0, -100 });
        run ({ "fast", 44100, 1024, 600, ClockCase::skewed, 0, 0, 0, 100 });
        run ({ "uplink", 48000, 128, 160, ClockCase::upload });
        run ({ "arm during upload", 48000, 128, 6, ClockCase::lateArm });
    }
private:
    void run (const ClockCase& test)
    {
        beginTest (test.label);
        const int rate = test.rate, block = test.block;
        const bool room = test.shape == ClockCase::roomC, meter = test.shape == ClockCase::upload;
        const bool loss = test.shape == ClockCase::packetLoss;
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine mix ("Local\\LiveMix.Clock." + juce::Uuid().toString());
        MixDocument doc (mix);
        auto& audio = mix.getCollab();
        TakeDirectory directory (audio);
        st::StudioController controller (mix.getStudio(), doc, settings);
        doc.applyToEngine();
        audio.setWireRate (rate);
        mix.prepare (rate, block, juce::BigInteger (3));
        const auto roster = collabtest::rosterFor ({ 1, 2 });
        audio.applyRoster (roster, 1);
        controller.setPartnerDirectory (&directory);
        controller.windowOpened();
        if (! expectOk (controller.saveAs (temp.path.getChildFile ("clock.lmrec")).wasOk())) return;
        const auto id = controller.getSession().tracks.back().id;
        controller.setRecArm (id, true);
        audio.setMonitor (1.0f, true);
        expect (controller.recordingBlock() == st::RecordingBlock::partnerNotReady);

        // A phase ramp encodes the sender position. Its first difference
        // catches duplicate or skipped frames, including across packet seams.
        constexpr int cycle = 37 * framesPerPacket;
        const double angle = juce::MathConstants<double>::twoPi / cycle;
        std::array<collabtest::Packet, 37> signal;
        for (int i = 0; i < (int) signal.size(); ++i)
        {
            std::array<float, framesPerPacket> x, y;
            for (int j = 0; j < framesPerPacket; ++j)
            {
                x[j] = (float) (0.4 * std::cos ((i * framesPerPacket + j) * angle));
                y[j] = (float) (0.2 * std::sin ((i * framesPerPacket + j) * angle));
            }
            packPcm24 (signal[i].payload.data(), x.data(), y.data(), framesPerPacket);
        }
        const auto plugin = collabtest::tone (0, -0.91f);
        const double period = framesPerPacket / (rate * (1.0 + test.skew * 1.e-6));
        const auto arrival = [&] (int index)
        {
            const double t = index * period;
            if (test.shape == ClockCase::forward)
                return t < 4 ? t + 0.500 : std::max (4.600, t); // refill discards 500 ms of backlog
            if (room && t >= 0.25 && t < 0.5)
                return t + std::min (0.5 - t, 0.035 - period); // 35 ms first-second floor
            if (test.interval && t >= test.interval && t < test.seconds)
            {
                const double event = std::floor (t / test.interval);
                double startTime = event * test.interval;
                if (rate == 44100 && ! room)
                {
                    // A 1024-frame callback straddles the 11 ms burst. Preserve
                    // this arrival phase as the fill target grows by one packet.
                    const double toFirstPull = 0.1033 + event * 0.00027;
                    startTime = std::ceil ((startTime + toFirstPull) * rate / block) * block / rate - toFirstPull;
                }
                if (t < startTime) return t;
                const double elapsed = t - startTime;
                // Starting with the first late packet, catch up over 11 ms.
                return t + test.burst * std::max (0.0, 1.0 - elapsed / (test.burst + 0.011));
            }
            if (meter && t >= 3) return t + 0.050;
            if (test.shape == ClockCase::devicePause && t >= 3) return t + test.pause;
            return t + (test.skew ? (index * 71 % 101) * 0.000019 : 0.0);
        };
        juce::AudioBuffer<float> output (2, block);
        std::vector<std::array<float, 2>> heard;
        struct Event { double peak = 0, firstBack = 0, final = 0; };
        std::vector<Event> events (test.interval ? (int) ((test.seconds - 1) / test.interval) : 0);
        int next = 0, rawNext = 0, start = -1, device = 0, dark = 0, darkBefore = 0, darkDuring = 0;
        double peak = 0, settled = 0, target = 0, initialTarget = 0, finalError = 0, readyMs = 0;
        bool levels = true, ready = false;
        const auto deliver = [&] (double now)
        {
            const auto send = [&] (int i, bool raw)
            {
                if (loss && i * period >= 3 && i * period < 3 + test.pause) return;
                const auto* pcm = signal[(size_t) i % signal.size()].payload.data();
                c::HeaderV2 h;
                h.session = roster.session; h.origin = h.linkSender = 2; h.seq = i;
                h.firstFrame = i * framesPerPacket; h.frames = framesPerPacket;
                h.streamEpoch = h.rosterRevision = 1;
                h.flags = c::Flags::stereoPcm24; h.payloadBytes = audioBytes;
                if (! raw) audio.receiveV2 (h, test.skew ? pcm : plugin.payload.data(), (uint64_t) (arrival (i) * 1.e9));
                else
                {
                    h.kind = c::Kind::rawAudio; h.payloadBytes = c::rawAudioBytes;
                    audio.receiveRaw (h, { { c::RawKey { 1, 1 } }, pcm });
                }
            };
            while (arrival (next) <= now + 1.e-10) send (next++, false);
            while (arrival (rawNext) + (test.shape == ClockCase::lateArm && rawNext >= 8 ? 0.050 : 0) <= now + 1.e-10)
                send (rawNext++, true);
        };
        const int length = rate * test.seconds;
        while (start < 0 || device - start < length)
        {
            const double now = (double) device / rate;
            deliver (now);
            if (start < 0 && now >= (meter ? 10 : 2))
            {
                controller.syncPartners();
                if (! expectOk (controller.getPartnerState (id).readyToRecord && controller.record().isEmpty())) return;
                start = device;
            }
            const int count = start < 0 ? block : std::min (block, length - (device - start));
            mix.renderBlock (nullptr, 0, output.getArrayOfWritePointers(), 2, count);
            const auto s = audio.getRawPlayback (2, 1, 1);
            if (! ready && s.playback == RawPlayback::receiving)
            {
                ready = true;
                controller.syncPartners();
                readyMs = (now - arrival (0)) * 1000;
                expect (readyMs <= 150 && controller.recordingBlock() == st::RecordingBlock::none);
            }
            if (meter && now > 3.055)
            {
                const float l = controller.readInputLevel (id, 0), r = controller.readInputLevel (id, 1);
                levels &= l <= 0.401f && r <= 0.201f;
                dark = l == 0 || r == 0 ? dark + block : 0;
                auto& longest = start < 0 ? darkBefore : darkDuring;
                longest = std::max (longest, dark);
            }
            if (start >= 0)
            {
                if (test.skew) heard.push_back ({ output.getSample (0, block - 1), output.getSample (1, block - 1) });
                const double error = std::abs (s.alignmentMs);
                finalError = s.alignmentMs;
                peak = std::max (peak, error);
                if (device - start >= 120 * rate) settled = std::max (settled, error);
                if (test.interval && now >= test.interval && now < test.seconds)
                {
                    const int index = (int) (now / test.interval);
                    auto& e = events[(size_t) index - 1];
                    if (error > e.peak) { e.peak = error; e.firstBack = error > 5 ? -1 : 0; }
                    if (e.firstBack < 0 && error <= 5 && audio.getStats().state == CollabPlayout::State::playing)
                        e.firstBack = now - index * test.interval;
                    e.final = error;
                }
                target = std::max (target, audio.getStats().targetMs);
                if (now < 3 || ! initialTarget) initialTarget = audio.getStats().targetMs;
                if (! mix.getStudio().isRecording()) break;
            }
            device += count;
        }
        controller.stopTransport();
        deliver ((double) device / rate + 0.1); // packets in flight when the take ends
        controller.stop();
        const auto q = controller.getTakeQuality (id);
        const auto& clips = controller.getSession().findTrack (id)->clips;
        if (! expectOk (device - start == length && clips.size() == 1 && q.frames == (uint64_t) length)) return;
        auto wav = st::audio::openWave (clips[0].file);
        if (! expectOk (wav && wav->lengthInSamples == length && wav->sampleRate == rate && wav->numChannels == 2)) return;
        juce::AudioBuffer<float> samples (2, 16384);
        int firstBad = -1;
        double x = 0, y = 0, wave = 0, phaseBefore = 0, phaseAfter = 0;
        double prevL = 0, prevR = 0, maxPpm = 0;
        for (int a = 0; a < length; a += samples.getNumSamples())
        {
            const int n = std::min (samples.getNumSamples(), length - a);
            if (! wav->read (&samples, 0, n, a, true, true)) { expect (false, "WAV read"); return; }
            for (int j = 0; j < n; ++j)
            {
                const int f = a + j;
                const double l = samples.getSample (0, j) / 0.4, r = samples.getSample (1, j) / 0.2;
                const double time = (double) (f + start) / rate;
                if (! test.pause || time < 2.95 || time > 3.10 + test.pause)
                {
                    const double step = (x * r - y * l) / angle;
                    if (firstBad < 0 && ((f && (x * l + y * r < 0.99 || std::abs (step - 1) >= 0.02))
                                         || std::abs (l * l + r * r - 1) >= 0.01))
                    {
                        logMessage ("takeclock bad " + juce::String (f) + " step " + juce::String (step, 5) + " sample "
                                    + juce::String (x, 6) + "," + juce::String (y, 6) + " -> " + juce::String (l, 6) + "," + juce::String (r, 6));
                        firstBad = f;
                    }
                }
                if (! test.pause && f % 1000 == 0)
                {
                    if (f)
                    {
                        const double delta = std::atan2 (prevL * r - prevR * l, prevL * l + prevR * r);
                        maxPpm = std::max (maxPpm, std::abs (delta / (1000 * angle) - 1) * 1.e6);
                    }
                    prevL = l; prevR = r;
                }
                if (test.pause && f == 0) phaseBefore = std::atan2 (r, l);
                if (test.pause && f == length - 1)
                    phaseAfter = std::atan2 (r, l) - angle * (f - (loss ? 0 : test.pause * rate));
                if (test.skew && f >= rate * 120 && (f + 1) % block == 0)
                {
                    const auto& sample = heard[(size_t) f / block];
                    const double cross = sample[0] * r - 2 * sample[1] * l;
                    const double dot = sample[0] * l + 2 * sample[1] * r;
                    if (dot <= 0.35 && firstBad < 0) firstBad = f;
                    wave = std::max (wave, std::abs (std::atan2 (cross, dot)) * 1000 / (angle * rate));
                }
                x = l; y = r;
            }
        }
        const auto gap = q.silentFrames + q.playoutSilentFrames + q.concealedFrames;
        juce::String log = "takeclock " + juce::String (test.label) + " target=" + juce::String (initialTarget, 2)
            + ".." + juce::String (target, 2) + " underruns=" + juce::String (audio.getStats().underruns)
            + " PLC=" + juce::String (q.concealedFrames) + " zeros=" + juce::String (gap - q.concealedFrames)
            + " peak=" + juce::String (peak, 4) + " settled=" + juce::String (settled, 4) + " WAV=" + juce::String (wave, 4)
            + " ppm=" + juce::String (maxPpm, 2) + " ready=" + juce::String (readyMs, 2) + " end=" + juce::String (finalError, 2)
            + " dark=" + juce::String (darkBefore) + "/" + juce::String (darkDuring);
        for (auto e : events) log += " " + juce::String (e.peak, 2) + "/" + juce::String (e.firstBack, 2) + "/" + juce::String (e.final, 2);
        logMessage (log);
        expect (firstBad < 0, "PCM order and channel content, frame " + juce::String (firstBad));
        if (test.pause)
        {
            expect (std::abs (gap - test.pause * rate) <= 1, "only the actual interruption");
            const double phaseError = std::remainder (phaseAfter - phaseBefore, juce::MathConstants<double>::twoPi) / angle;
            expect (std::abs (phaseError) < 2 * block, "no extra slip after resuming: " + juce::String (phaseError, 3));
        }
        else
        {
            expect (gap == 0, "no replacement of received PCM");
            expect (maxPpm <= 1000, "pitch measured from the WAV");
        }
        if (test.interval) expect (audio.getStats().underruns >= events.size() && peak < (test.burst > 0.2 ? 500 : 100));
        if (test.burst == 0.100)
            for (const auto& e : events) expect (e.firstBack >= 0 && e.firstBack < test.interval, "returns within 5 ms");
        if (test.shape == ClockCase::forward) expect (peak > 450 && finalError > 0 && finalError < peak - 5);
        if (room) expect (std::abs (initialTarget - 35) < 0.1 && std::abs (target - 95) < 1);
        if (test.skew) expect (settled < 2 && wave < 2);
        if (meter) expect (levels && std::max (darkBefore, darkDuring) <= rate / 10);
    }

    bool expectOk (bool value)
    {
        expect (value);
        return value;
    }
};
static TakeClockTests takeClockTests;
}
}
