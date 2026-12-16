#include "LiveMixCollabTestStar.h"
#include "LiveMixSettings.h"
#include "LiveMixStudioEngineTestAccess.h"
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

struct PauseDirectory final : st::PartnerDirectory
{
    PauseDirectory (CollabAudio& a, bool mono) : audio (a), web (mono) {}
    std::vector<st::PartnerPeer> peers() const override
    {
        return { { 2, "Singer", web, true, st::PartnerStatus::readyToArm, 1, 1 } };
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
    bool web;
};

enum class Line { native, web100, web300, relay };
enum class Event { pause, recover, startInside, stopInside, stopAfter, twice, jitter, loss, backlog };
struct PauseCase
{
    Line line;
    Event event;
    int ms, rate = 48000, block = 128, recoveryMs = 0, extraMs = 0;
};

// Integrate the announced step from the initial position, subtracting only
// known pauses. A block crossing a stop still has one step for the whole
// block. Preserve its fractional phase when priming the reference filter.
struct Reference
{
    std::vector<float> wire;
    std::vector<double> storage = std::vector<double> ((lm_asrc_size (2) + sizeof (double) - 1) / sizeof (double));
    lm_asrc* filter = reinterpret_cast<lm_asrc*> (storage.data());
    int next = -1, pause = 0, remaining = 0, fade = 0;
    double coordinate = -1;
    std::vector<int> stops;
    struct Gap { int start, frames; };
    std::vector<Gap> gaps;
    CollabPlc plc;
    bool loss = false;
    std::function<int (int)> observedGap;
    std::function<bool (int, int)> packetLate;
    const int fadeFrames;
    explicit Reference (int rate) : fadeFrames ((int) std::lround (0.005 * rate))
    {
        lm_asrc_init (filter, 2, rate, rate);
        plc.prepare (rate);
    }

    void prime (double first)
    {
        next = (int) first;
        lm_asrc_prime (filter, first - next, wire.data() + 2 * std::max (0, next - 32), std::min (32, next));
    }
    void render (const RawSpan& span, int device, int duration, juce::AudioBuffer<float>& expected)
    {
        if (! span.frames) return;
        if (next < 0) prime (coordinate = span.first);
        const double step = 1.0 + span.ppm * 1.e-6;
        lm_asrc_set_correction_ppm (filter, span.ppm);
        for (int i = 0; i < span.frames; ++i)
        {
            const int t = device + i;
            if (packetLate && next % framesPerPacket == 0 && packetLate (next, t))
            {
                if (gaps.empty() || gaps.back().start + gaps.back().frames != t)
                    gaps.push_back ({ t, 0 });
                gaps.back().frames += framesPerPacket;
                remaining = framesPerPacket;
                std::fill_n (wire.data() + 2 * next, 2 * framesPerPacket, 0.0f);
            }
            else if (pause < (int) stops.size() && next >= stops[pause])
            {
                if (observedGap) duration = observedGap (t);
                gaps.push_back ({ t, duration });
                remaining = duration;
                ++pause;
            }
            if (! loss && remaining > 0) { --remaining; fade = fadeFrames; continue; }
            if (fade == fadeFrames)
            {
                prime (coordinate + (i * step - gaps.back().frames));
                coordinate -= gaps.back().frames;
            }
            float pair[2] {};
            int used = 0;
            lm_asrc_process (filter, wire.data() + 2 * next, (int) wire.size() / 2 - next, &used, pair, 1);
            next += used;
            if (loss)
            {
                if (remaining > 0) { --remaining; plc.conceal (pair, 1); }
                else plc.receive (pair, 1);
            }
            const float gain = fade ? 1.0f - (float) --fade / fadeFrames : 1.0f;
            for (int ch = 0; ch < 2; ++ch) expected.setSample (ch, device + i, pair[ch] * gain);
        }
        coordinate += span.frames * step;
    }
};

class PauseTests final : public juce::UnitTest
{
public:
    explicit PauseTests (bool afterGap = false)
        : juce::UnitTest (afterGap ? "LiveMix Collab resumed raw" : "LiveMix Collab pause deadline", "LiveMix"),
          resumed (afterGap) {}
    void runTest() override
    {
        if (resumed)
        {
            for (auto line : { Line::native, Line::web100, Line::web300 })
            {
                run ({ line, Event::pause, 1400, 48000, 128, 500, 35 });
                run ({ line, Event::pause, 1400, 48000, 128, 1000, 100 });
                run ({ line, Event::pause, 10000, 48000, 128, 500, 35 });
                for (int ms : { 1400, 10000 })
                    run ({ line, Event::pause, ms, 48000, 128, 0, 100 });
            }
            run ({ Line::web100, Event::pause, 1400, 44100, 1024, 500, 35 });
            run ({ Line::web100, Event::pause, 1400, 44100, 1024, 0, 100 });
            run ({ Line::relay, Event::pause, 1400, 48000, 128, 500, 35 });
            run ({ Line::web100, Event::stopAfter, 1400, 48000, 128, 0, 100 });
            for (auto line : { Line::native, Line::web100 })
                for (int ms : { 300, 800, 1500 })
                {
                    run ({ line, Event::backlog, 2000, 48000, 128, ms });
                    run ({ line, Event::backlog, 2000, 48000, 256, ms });
                    run ({ line, Event::backlog, 2000, 44100, 1024, ms });
                }
            run ({ Line::native, Event::backlog, 1500, 48000, 128, 800 });
            return;
        }
        run ({ Line::native, Event::recover, 350, 48000, 128, 640 });
        run ({ Line::native, Event::recover, 350, 44100, 1024, 640 });
        run ({ Line::relay, Event::recover, 350, 48000, 128, 640 });
        run ({ Line::native, Event::recover, 350, 48000, 128, 4000 });
        run ({ Line::native, Event::recover, 350, 48000, 128, 15000 });
        run ({ Line::native, Event::recover, 500, 48000, 128, 11 });
        run ({ Line::native, Event::loss, 2000 });
        for (auto line : { Line::native, Line::web100, Line::web300 })
            for (int ms : { 310, 500, 1400, 10000 })
                run ({ line, Event::pause, ms });
        run ({ Line::web100, Event::jitter, 500 });
        run ({ Line::web100, Event::startInside, 1400 });
        run ({ Line::web100, Event::stopInside, 1400 });
        run ({ Line::native, Event::stopAfter, 500 });
        run ({ Line::web100, Event::stopAfter, 1400 });
        run ({ Line::web300, Event::stopAfter, 1400 });
        run ({ Line::web100, Event::twice, 1400 });
    }
private:
    const bool resumed;
    void run (PauseCase test)
    {
        const int rate = test.rate, block = test.block, duration = rate * test.ms / 1000;
        const bool web = test.line == Line::web100 || test.line == Line::web300;
        const bool relay = test.line == Line::relay;
        const bool recovery = test.event == Event::recover;
        const bool backlog = test.event == Event::backlog;
        const char* names[] { "pause", "recover", "startInside", "stopInside", "stopAfter", "twice", "jitter", "loss", "backlog" };
        const auto label = juce::String (web ? (test.line == Line::web100 ? "web100" : "web300") : relay ? "relay" : "native")
                         + "-" + names[(int) test.event] + "-" + juce::String (test.ms) + "-"
                         + juce::String (test.recoveryMs) + "-" + juce::String (rate)
                         + (resumed ? "-extra" + juce::String (test.extraMs) : juce::String())
                         + (backlog ? "-block" + juce::String (block) : juce::String());
        beginTest (label);
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine mix ("Local\\LiveMix.Pause." + juce::Uuid().toString());
        MixDocument doc (mix);
        auto& audio = mix.getCollab();
        PauseDirectory directory (audio, web);
        st::StudioController controller (mix.getStudio(), doc, settings);
        doc.applyToEngine();
        audio.setWireRate (rate);
        mix.prepare (rate, block, juce::BigInteger (3));
        collabtest::Star star;
        const auto roster = relay ? star.roster : collabtest::rosterFor ({ 1, 2 }, 1, web ? 2 : 0);
        const c::RawKey key { relay ? 3u : 1u, 1 };
        if (relay)
        {
            star.connect();
            expect (star.start (3, 2) == key.requestId);
            star.drain();
        }
        audio.applyRoster (roster, key.requesterId);
        controller.setPartnerDirectory (&directory);
        controller.windowOpened();
        if (! check (controller.saveAs (temp.path.getChildFile ("pause.lmrec")).wasOk())) return;
        const auto id = controller.getSession().tracks.back().id;
        controller.setRecArm (id, true);

        const int stop = (rate * 3 / 2) / framesPerPacket * framesPerPacket;
        const int second = stop + 3 * rate;
        const int start = test.event == Event::startInside ? stop + rate / 2 : rate * 4 / 5;
        const int end = test.event == Event::stopInside ? stop + rate * 3 / 4
                      : test.event == Event::stopAfter ? stop + duration + (web ? 7200 : 1920)
                      : test.event == Event::twice ? second + duration * 2 + 2 * rate
                      : resumed && test.ms == 1400 && test.extraMs == 35 ? start + rate * 16
                      : stop + duration + (backlog && test.recoveryMs == 800 ? 10 : 2) * rate + rate * test.recoveryMs / 1000;
        const int length = end - start;
        Reference reference (rate);
        reference.loss = test.event == Event::loss || backlog;
        if (! recovery && ! backlog) reference.stops = { stop };
        if (test.event == Event::twice) reference.stops.push_back (second);
        const int packets = (end + 2 * rate) / framesPerPacket;
        reference.wire.resize (packets * framesPerPacket * 2);
        std::vector<collabtest::Packet> data ((size_t) packets);
        for (int p = 0; p < packets; ++p)
        {
            std::array<float, framesPerPacket> l, r;
            for (int j = 0; j < framesPerPacket; ++j)
            {
                const double phase = (p * framesPerPacket + j) * 0.019;
                l[j] = (float) (0.43 + 0.21 * std::sin (phase));
                r[j] = (float) (0.28 * std::cos (phase));
            }
            auto* pcm = data[p].payload.data();
            auto* dst = reference.wire.data() + 2 * p * framesPerPacket;
            if (web)
            {
                packPcm16 (pcm, l.data(), framesPerPacket);
                unpackPcm16 (pcm, l.data(), framesPerPacket);
                for (int j = 0; j < framesPerPacket; ++j) dst[2 * j] = dst[2 * j + 1] = l[j];
            }
            else
            {
                packPcm24 (pcm, l.data(), r.data(), framesPerPacket);
                unpackPcm24 (pcm, dst, framesPerPacket);
            }
        }
        if (test.event == Event::loss) std::fill_n (reference.wire.data() + 2 * stop, 2 * duration, 0.0f);
        const auto arrival = [&] (int frame)
        {
            // A radio stall during initial fill raises the actual web target.
            if (test.line == Line::web300 && frame > 0 && frame < 14280) return 14280.0;
            if (frame < stop || test.event == Event::loss) return (double) frame;
            if (recovery || backlog)
                return frame + duration * std::max (0.0, 1.0 - (frame - stop) / (duration + rate * test.recoveryMs / 1000.0));
            if (test.extraMs)
            {
                // A mobile radio queues the first packets after the device
                // resumes. A zero drain time delivers the whole batch at once.
                const auto extra = rate * test.extraMs / 1000.0;
                return frame + duration + extra * std::max (0.0, 1.0 - (frame - stop) / (extra + rate * test.recoveryMs / 1000.0));
            }
            const double jitter = test.event == Event::jitter ? (10 - 10 * std::cos ((frame - stop) * 0.0009)) * 48 : 0;
            return frame + duration + (test.event == Event::twice && frame >= second ? duration : 0) + jitter;
        };
        if (backlog)
        {
            // A large callback may have the first recovered packet but
            // still miss later ones. Check each packet at its own deadline.
            reference.packetLate = [&] (int frame, int t)
            {
                const int due = start + (t + rate - start) / block * block;
                return frame >= stop && arrival (frame) > due + 1.e-7;
            };
        }
        else if (test.extraMs && test.event != Event::stopAfter)
        {
            // Determine the observable residual from the scheduled packet
            // times on the device grid. The last part of the queue can still
            // be draining when the first resumed sample is due.
            reference.observedGap = [&] (int first)
            {
                int lag = end, packet = stop;
                for (int d = start; d < end; d += block)
                {
                    while (arrival (packet) <= d)
                    {
                        lag = std::min (lag, d - packet);
                        packet += framesPerPacket;
                    }
                    if (d + block > first + rate + lag) break;
                }
                return lag;
            };
        }
        const auto plugin = collabtest::tone (0, -0.91f);
        juce::AudioBuffer<float> actual (2, length), expected (2, end);
        actual.clear(); expected.clear();
        int sent = 0, relayed = 0;
        double target = 0, peakErrorMs = 0, finalErrorMs = 0;
        double maxSlip = 0, initialOffset = 0, endLag = 0;
        bool frozen = true;
        const auto deliver = [&] (int device)
        {
            if (relay) { star.tick ((uint64_t) device * 1000 / rate); star.drain(); }
            while (arrival (sent * framesPerPacket) <= device + 1.e-7)
            {
                if (test.event == Event::loss && sent * framesPerPacket >= stop && sent * framesPerPacket < stop + duration)
                { ++sent; continue; }
                const auto* pcm = data[sent].payload.data();
                c::HeaderV2 h;
                h.session = roster.session; h.origin = 2; h.linkSender = relay ? 1 : 2; h.seq = sent;
                h.firstFrame = sent++ * framesPerPacket; h.frames = framesPerPacket;
                h.streamEpoch = h.rosterRevision = 1;
                h.flags = web ? c::Flags::monoPcm16 : c::Flags::stereoPcm24;
                h.payloadBytes = web ? c::monoPcm16Bytes : audioBytes;
                audio.receiveV2 (h, web ? pcm : plugin.payload.data(), (uint64_t) (arrival ((int) h.firstFrame) * 1.e9 / rate));
                if (web) continue;
                h.kind = c::Kind::rawAudio; h.payloadBytes = c::rawAudioBytes;
                if (! relay) { audio.receiveRaw (h, { { key }, pcm }); continue; }
                // Both directed leases and the host's single-key downlink.
                std::array<uint8_t, c::rawAudioBytes> bytes;
                c::RawAudioView view;
                if (star.nodes[1]->acceptFrame (2, 1, key, h.firstFrame, star.ms, 1)
                    && writeRawAudio (bytes.data(), bytes.size(), { { key }, pcm })
                    && readRawAudio (bytes.data(), bytes.size(), view)
                    && star.nodes[3]->acceptFrame (2, 1, view.keys[0], h.firstFrame, star.ms, 1))
                {
                    audio.receiveRaw (h, view);
                    ++relayed;
                }
            }
        };
        MixSession mixer;
        for (int device = 0; device < end + rate;)
        {
            const int n = std::min (block, (device < start ? start : device < end ? end : end + rate) - device);
            if (device == end)
            {
                controller.stopTransport();
                if (! resumed || test.event != Event::stopAfter) controller.stop();
                else
                {
                    // Let the real writer drain to the pending restart before
                    // advancing simulated time through the rest of its wait.
                    expect (recording::checks::waitFor ([&]
                    {
                        const auto progress = controller.getTakeQuality (id);
                        return progress.concealedFrames + progress.playoutSilentFrames >= (uint64_t) (duration - block);
                    }, 250));
                }
            }
            // Keep the simulated source and device running during the
            // writer's 250 ms wait, then block before the device reaches D.
            if (resumed && test.event == Event::stopAfter && device == end + 150 * block) controller.stop();
            deliver (device);
            if (device < stop) target = std::max (target, audio.getStats (relay ? 1 : 0).targetMs);
            if (device == start)
            {
                controller.syncPartners();
                if (! check (controller.getPartnerState (id).readyToRecord && controller.record().isEmpty())) return;
            }
            audio.renderSources (n, [&] (const auto& raw, const auto& plans)
            {
                for (size_t k = 0; k < raw.size(); ++k)
                {
                    const auto& b = raw[k];
                    if (b.participantId != 2 || ! plans[k]) continue;
                    const auto& plan = *plans[k];
                    if (backlog && device < end && plan.span.frames)
                    {
                        // The sender never paused. Its original coordinate
                        // includes the advertised slew but no segment shift.
                        if (device < stop) initialOffset = plan.span.first - device;
                        else
                        {
                            maxSlip = std::max (maxSlip, std::abs (reference.coordinate - plan.span.first));
                            endLag = device + initialOffset - plan.span.first;
                        }
                    }
                    if (device < end) reference.render (plan.span, device, duration, expected);
                    if (device >= start && device < end)
                    {
                        st::PartnerRawBlocks inputs {};
                        inputs[0] = { 2, 1, 1, b.channels, n, nullptr, nullptr, true, 0, 0, &plan };
                        juce::AudioBuffer<float> mic (2, n), playback (2, n);
                        mic.clear();
                        st::StudioEngineTestAccess::chunk (mix.getStudio(), mixer, mic, inputs, playback);
                    }
                    const int pos = device - rate - start;
                    const int first = std::max (0, -pos);
                    if (first < n)
                        for (int ch = 0; ch < b.channels; ++ch)
                            actual.copyFrom (ch, pos + first, (ch ? b.right : b.left) + first, n - first);
                }
            });
            const auto rawStats = audio.getRawPlayback (2, 1, 1);
            if (recovery && device >= stop && device < end)
            {
                finalErrorMs = rawStats.alignmentMs;
                peakErrorMs = std::max (peakErrorMs, std::abs (finalErrorMs));
            }
            if (! recovery && device < end && device > stop + duration + rate / 25 && device < stop + rate * 9 / 10)
                frozen &= rawStats.trackingPpm == 0;
            // The device is simulated, the take writer runs on a real thread.
            if (device / (rate / 2) != (device + n) / (rate / 2)) juce::Thread::sleep (8);
            device += n;
        }
        const auto q = controller.getTakeQuality (id);
        const auto& clips = controller.getSession().findTrack (id)->clips;
        if (! check (clips.size() == 1 && q.frames == (uint64_t) length))
        {
            logMessage ("frames=" + juce::String (q.frames) + " expected=" + juce::String (length));
            return;
        }
        auto wav = st::audio::openWave (clips[0].file);
        if (! check (wav && wav->lengthInSamples == length && wav->numChannels == (web ? 1u : 2u))) return;
        juce::AudioBuffer<float> samples (wav->numChannels, length);
        if (! check (wav->read (&samples, 0, length, 0, true, true))) return;
        int wanted = 0, repeated = 0, mismatches = 0, phase = 0, fade = 0, firstBad = -1;
        const int plcLimit = rate * 60 / 1000;
        int resumedAt = start, plcBudget = 0;
        for (auto [a, count] : reference.gaps)
        {
            resumedAt = a + count;
            wanted += std::max (0, std::min (resumedAt, end) - std::max (start, a));
            plcBudget += std::min (count, plcLimit);
        }
        const int tail = std::clamp (end - resumedAt, 0, rate / 10);
        int realTail = 0;
        for (int j = 0; j < length; ++j)
        {
            const int t = start + j;
            bool gap = false, ramp = false;
            for (auto [a, count] : reference.gaps)
            {
                if (t >= a && t < a + count)
                {
                    gap = true;
                    if (t >= a + plcLimit && samples.getSample (0, j) != 0) ++repeated;
                }
                if (t >= a + count && t < a + count + reference.fadeFrames) ramp = true;
            }
            for (int ch = 0; ch < samples.getNumChannels(); ++ch)
            {
                const auto pcm = [] (float x) { return std::llround (x * 8388608.0); };
                const auto got = pcm (samples.getSample (ch, j));
                if (! ch && j >= length - tail && got && got == pcm (expected.getSample (ch, t))) ++realTail;
                if (got != pcm (actual.getSample (ch, j))) ++mismatches;
                if ((! gap || backlog) && got != pcm (expected.getSample (ch, t)))
                {
                    if (firstBad < 0) firstBad = j;
                    if (ramp) ++fade; else ++phase;
                }
            }
        }
        const auto missing = q.concealedFrames + q.playoutSilentFrames + q.silentFrames;
        const auto stats = audio.getRawPlayback (2, 1, 1);
        logMessage ((resumed ? "resume4 " : "pause3 ") + label + " target=" + juce::String (target, 2) + " want=" + juce::String (wanted)
            + " PLC=" + juce::String (q.concealedFrames) + " gap=" + juce::String (missing)
            + " repeat=" + juce::String (repeated) + " readers=" + juce::String (mismatches)
            + " phase=" + juce::String (phase) + " fade=" + juce::String (fade) + " first=" + juce::String (firstBad)
            + " late=" + juce::String (stats.latePackets) + " relayed=" + juce::String (relayed)
            + " peakMs=" + juce::String (peakErrorMs, 2) + " endMs=" + juce::String (finalErrorMs, 2)
            + (resumed ? " tail=" + juce::String (realTail) + "/" + juce::String (tail) : juce::String())
            + (backlog ? " slipFrames=" + juce::String (maxSlip, 3)
                       + " endLagMs=" + juce::String (endLag * 1000 / rate, 3) : juce::String()));
        expect (! web || std::abs (target - (test.line == Line::web100 ? 100 : 300)) < 1);
        expect (! relay || relayed == sent);
        expect (backlog ? ! reference.gaps.empty() : reference.gaps.size() == reference.stops.size());
        expect (frozen, "no position tracking across a possible pause");
        expect (missing == (uint64_t) wanted && stats.latePackets <= (backlog ? (uint64_t) wanted / framesPerPacket : 0),
                "replace only the stop or packets that missed their original deadlines");
        expect (! repeated && q.concealedFrames <= (uint64_t) plcBudget, "no audio after 60 ms of PLC until restart");
        expect (! mismatches, "delayed device and WAV agree sample by sample");
        expect (! fade && ! phase, "original PCM order and 5 ms fade from the first resumed sample");
        if (resumed) expect (tail > 0 && realTail == tail, "take ends with real source PCM");
        if (backlog) expect (maxSlip == 0, "the drained queue stays on the original source timeline");
    }
    bool check (bool value) { expect (value); return value; }
};
static PauseTests pauseTests;
static PauseTests resumedTests (true);
}
}
