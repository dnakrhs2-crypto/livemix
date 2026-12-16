#include "LiveMixCollabSessionFixtures.h"
#include "LiveMixCollabTestHelpers.h"
#include "CollabPartnerDirectory.h"
#include "MixDocument.h"
#include "studio/StudioController.h"
#include "studio/StudioAudio.h"
#include "lm_asrc.h"
#include "TestGainPlugin.h"
#include "../livemix/src/ui/MainComponent.h"
#include "ui/studio/StudioWindow.h"
#include <type_traits>
#if defined (_DEBUG)
#include <crtdbg.h>
#endif

namespace gocue::tests
{
namespace
{
namespace st = livemix::studio;
using Status = st::PartnerStatus;
static_assert (! std::is_convertible_v<c::AudioSourceView, st::PartnerRawBlock>);
static_assert (! std::is_convertible_v<juce::AudioBuffer<float>, st::PartnerRawBlock>);

constexpr int frames = 120;
using Block = std::array<float, frames>;
using Access = CollabSessionTestAccess;

#if defined (_DEBUG)
thread_local bool measuring = false;
thread_local unsigned heapCalls = 0;
int __cdecl allocationHook (int, void*, size_t, int, long, const unsigned char*, int)
{
    if (measuring) ++heapCalls;
    return TRUE;
}
#endif

struct ReplacementTone final : TestGainPlugin
{
    ReplacementTone() : TestGainPlugin (0) {}
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        ++processCount;
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
                buffer.setSample (ch, i, i % 24 < 12 ? 0.75f : -0.75f);
    }
};

juce::Uuid trackFor (const st::StudioController& controller, uint32_t peer)
{
    for (const auto& t : controller.getSession().tracks)
        if (t.partner && controller.getPartnerState (t.id).participantId == peer) return t.id;
    return juce::Uuid::null();
}

bool readyToArm (const st::StudioController& controller, uint32_t peer)
{
    const auto id = trackFor (controller, peer);
    return ! id.isNull() && controller.getPartnerState (id).canArm;
}

bool createRoom (V2Fixture& host)
{
    host.session->createRoom ("Host");
    return until ([&] { return Access::current (*host.session).canCreateWebInvite; });
}

struct RecordingRoom
{
    V2Fixture host;
    MixDocument doc { host.engine };
    CollabPartnerDirectory directory { *host.session };
    st::StudioController controller { host.engine.getStudio(), doc, host.settings };
    juce::Uuid mic;
    Block local {};
    juce::AudioBuffer<float> output { 2, frames };

    explicit RecordingRoom (V2Service& service) : host (service)
    {
        host.settings.setRecordingOptions ({ recording::Format::wav, 320, host.directory.file.getFullPathName().toStdString() });
        doc.applyToEngine();
        host.engine.prepare (48000, frames, juce::BigInteger (3));
        controller.setPartnerDirectory (&directory);
        controller.windowOpened();
        if (controller.saveAs (host.directory.file.getChildFile ("take.lmrec")).failed()) throw std::runtime_error ("saveAs");
        mic = controller.getSession().tracks.front().id;
        local.fill (0.0625f);
    }
    void render()
    {
        const float* inputs[] { local.data() };
        host.engine.renderBlock (inputs, 1, output.getArrayOfWritePointers(), 2, frames);
    }
    bool join (V2Fixture& guest)
    {
        if (! createRoom (host)) return false;
        guest.session->joinRoom ("0842", "Singer");
        return until ([&] { return readyToArm (controller, 2); });
    }
    uint64_t handle() const
    {
        for (const auto& p : host.session->getStudioPeers()) if (p.participantId == 2) return p.requestHandle;
        return 0;
    }
    bool authorised (V2Fixture& guest) const
    {
        return until ([&] { return guest.engine.getCollab().rawTicket() != 0
            && directory.state (2, handle()).status == Status::buffering; });
    }
};

// Leave the message-thread roster installation pending while UDP and audio run.
bool waitForTransport (const std::function<bool()>& done)
{
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + 2500;
    while (! done())
    {
        if (juce::Time::getMillisecondCounterHiRes() >= deadline) return false;
        juce::Thread::sleep (2);
    }
    return true;
}

// Put the first guest's real roster ACKs in flight. Both peers keep processing
// audio and control packets, including while the host replaces a pending roster.
struct DelayedRosterAcks
{
    juce::DatagramSocket socket { false };
    std::thread worker;
    std::atomic<bool> stop { false };
    std::atomic<c::Revision> allowThrough { UINT32_MAX }, offered { 0 }, held { 0 }, released { 0 }, lastRaw { 0 };
    std::function<bool (const c::HeaderV2&)> drop;

    ~DelayedRosterAcks() { stop = true; if (worker.joinable()) worker.join(); }
    int start (int host, int guest)
    {
        if (! socket.bindToPort (0, "127.0.0.1")) return 0;
        worker = std::thread ([this, host, guest]
        {
            std::map<c::Revision, std::vector<uint8_t>> pending;
            while (! stop)
            {
                while (! pending.empty() && pending.begin()->first <= allowThrough)
                {
                    const auto& [revision, ack] = *pending.begin();
                    socket.write ("127.0.0.1", host, ack.data(), (int) ack.size());
                    released = revision;
                    pending.erase (pending.begin());
                }
                if (socket.waitUntilReady (true, 10) != 1) continue;
                std::array<uint8_t, c::maxPacketBytes> data;
                juce::String address; int from = 0;
                const auto bytes = socket.read (data.data(), (int) data.size(), false, address, from);
                if (bytes <= 0) continue;
                c::HeaderV2 h; const uint8_t* payload = nullptr;
                if (readPacketV2 (data.data(), (size_t) bytes, h, payload))
                {
                    if (h.kind == c::Kind::rawAudio) lastRaw = h.rosterRevision;
                    if (drop && drop (h)) continue;
                    if (from == host && h.kind == c::Kind::roster) offered = h.rosterRevision;
                    if (from == guest && h.kind == c::Kind::rosterAck && h.rosterRevision > allowThrough)
                    {
                        pending[h.rosterRevision].assign (data.begin(), data.begin() + bytes);
                        held = h.rosterRevision;
                        continue;
                    }
                }
                socket.write ("127.0.0.1", from == host ? guest : host, data.data(), bytes);
            }
        });
        return socket.getBoundPort();
    }
};

// Equal clocks in these short takes. Independently filter the original wire
// samples at unity and index them from the initial monitor position. A player
// running PI on four-packet batches would impose its own varying pitch.
struct NominalPcm
{
    std::vector<double> storage = std::vector<double> ((lm_asrc_size (2) + sizeof (double) - 1) / sizeof (double));
    lm_asrc* filter = reinterpret_cast<lm_asrc*> (storage.data());
    std::array<std::vector<float>, 2> samples;
    NominalPcm() { lm_asrc_init (filter, 2, 48000, 48000); }

    void append (const uint8_t* pcm, bool mono = false)
    {
        std::array<float, 2 * frames> input, output;
        if (mono)
        {
            Block decoded;
            unpackPcm16 (pcm, decoded.data(), frames);
            for (int i = 0; i < frames; ++i) input[2 * i] = input[2 * i + 1] = decoded[i];
        }
        else unpackPcm24 (pcm, input.data(), frames);
        int used = 0;
        lm_asrc_process (filter, input.data(), frames, &used, output.data(), frames);
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < frames; ++i) samples[ch].push_back (output[2 * i + ch]);
    }
};

// No audio driver runs in the fixtures. Send a few blocks, let the real UDP
// worker publish them, then run the same number of device callbacks.
struct NativeStream
{
    RecordingRoom& room;
    V2Fixture& guest;
    uint32_t source;
    NominalPcm reference;
    std::array<std::vector<float>, 2> expected;
    juce::AudioBuffer<float> output { 2, frames };
    uint64_t next = 0, rawSent = 0;
    ReplacementTone* effect = nullptr;
#if defined (_DEBUG)
    unsigned measuredCalls = 0;
#endif

    NativeStream (RecordingRoom& r, V2Fixture& g, uint32_t sender = 2) : room (r), guest (g), source (sender)
    {
        MixSession session;
        session.addChannel();
        auto& mic = session.channels.front();
        mic.stereo = true;
        mic.on = true;
        guest.engine.applySession (session);
        auto plugin = std::make_unique<ReplacementTone>();
        effect = plugin.get();
        guest.engine.getChannelChain (mic.id)->addPlugin (std::move (plugin));
    }

    bool pump (int batches, bool compare = false, bool dropRaw = false, bool lossy = false)
    {
        for (int batch = 0; batch < batches; ++batch)
        {
            for (int i = 0; i < 4; ++i, ++next)
            {
                Block l, r;
                for (int j = 0; j < frames; ++j)
                {
                    const auto k = next * frames + j;
                    l[(size_t) j] = 0.2f * (float) std::sin (juce::MathConstants<double>::twoPi * k / 240.0);
                    r[(size_t) j] = 0.11f * (float) std::cos (juce::MathConstants<double>::twoPi * k / 240.0);
                }
                if (dropRaw)
                {
                    // An ordinary packet advances the clock without a raw datagram.
                    guest.engine.getCollab().pushLocal (l.data(), r.data(), frames, {});
                    continue;
                }
                const float* input[] { l.data(), r.data() };
                guest.engine.renderBlock (input, 2, output.getArrayOfWritePointers(), 2, frames);
                ++rawSent;
                std::array<uint8_t, audioBytes> pcm;
                packPcm24 (pcm.data(), l.data(), r.data(), frames);
                reference.append (pcm.data());
            }
            if (! waitForTransport ([&]
            {
                return room.host.engine.getCollab().getStats (source == 3 ? 1 : 0).received >= next
                    && (lossy || Access::transport (*room.host.session).getRawStats().delivered >= rawSent);
            })) return false;
            if (compare)
            {
                // Initial fill = 10 ms + one device block + half a packet.
                const auto start = next * frames - (480 + frames + frames / 2);
                for (int ch = 0; ch < 2; ++ch)
                {
                    auto first = reference.samples[ch].begin() + start;
                    expected[ch].insert (expected[ch].end(), first, first + 4 * frames);
                }
                const juce::ScopedLock held (CollabSourcesTestAccess::lifecycle (room.host.engine.getCollab()));
                std::thread callback ([&]
                {
#if defined (_DEBUG)
                    heapCalls = 0;
                    measuring = true;
#endif
                    for (int i = 0; i < 4; ++i) room.render();
#if defined (_DEBUG)
                    measuring = false;
                    measuredCalls += heapCalls;
#endif
                });
                callback.join();
            }
            else for (int i = 0; i < 4; ++i) room.render();
        }
        return true;
    }
};

template <typename Expected>
bool matchesTake (const st::StudioController& controller, const juce::Uuid& id, int index, int origin, int channelsInFile,
                  int count, Expected expected)
{
    const auto* track = controller.getSession().findTrack (id);
    if (! track || index >= (int) track->clips.size()) return false;
    const auto& clip = track->clips[(size_t) index];
    auto reader = st::audio::openWave (clip.file);
    if (! reader || reader->bitsPerSample != 24 || reader->numChannels != (unsigned) channelsInFile
        || reader->sampleRate != 48000 || reader->lengthInSamples != count || clip.position != origin
        || clip.length != count || clip.fileLength != count) return false;
    juce::AudioBuffer<float> samples (channelsInFile, count);
    if (! reader->read (&samples, 0, count, 0, true, true)) return false;
    for (int ch = 0; ch < channelsInFile; ++ch)
        for (int n = 0; n < count; ++n)
        {
            const auto actual = std::llround (samples.getSample (ch, n) * 8388608.0);
            const auto wanted = std::llround (expected (ch, n) * 8388608.0);
            if (actual != wanted) return false;
        }
    return true;
}

struct DirectoryListener final : juce::ChangeListener
{
    explicit DirectoryListener (CollabPartnerDirectory& d) : directory (d) { directory.partnerChanges.addChangeListener (this); }
    ~DirectoryListener() override { directory.partnerChanges.removeChangeListener (this); }
    void changeListenerCallback (juce::ChangeBroadcaster*) override
    {
        ++changes;
        for (const auto& p : directory.peers())
            if (p.participantId == 2 && p.support != Status::readyToArm) stable = false;
    }
    CollabPartnerDirectory& directory;
    int changes = 0;
    bool stable = true;
};

class CollabStudioTests final : public juce::UnitTest
{
public:
    CollabStudioTests() : UnitTest ("LiveMix Collab Studio raw takes", "LiveMix") {}
    void runTest() override
    {
        nativeTake();
        delayedTake();
        retryTake (false);
        retryTake (true);
        for (uint32_t source : { 1u, 2u, 3u })
        {
            rosterChanges (source, false);
            rosterChanges (source, true);
        }
        restartAndStop();
        webTake();
        application();
    }
private:
    bool require (bool condition) { expect (condition); return condition; }
    void nativeTake();
    void delayedTake();
    void retryTake (bool relay);
    void rosterChanges (uint32_t source, bool consecutive);
    void restartAndStop();
    void webTake();
    void application();
};
static CollabStudioTests collabStudioTests;

void CollabStudioTests::delayedTake()
{
    beginTest ("Studio WAV stays ordered through 100 ms and 600 ms network stalls and a monitor rebuffer");
    V2Service service;
    RecordingRoom room (service);
    V2Fixture singer (service);
    if (! require (room.join (singer))) return;
    auto& controller = room.controller;
    auto& audio = room.host.engine.getCollab();
    const auto id = trackFor (controller, 2);
    controller.setRecArm (room.mic, true);
    controller.setRecArm (id, true);
    if (! require (room.authorised (singer))) return;
    const auto request = room.host.session->getPartnerRawState (2, room.handle()).requestId;
    const auto plugin = collabtest::tone (0, -0.85f);
    constexpr int start = 60, end = 2240;
    for (int i = 0, sent = 0; i < end; ++i)
    {
        if (i == start && ! require (until ([&] { return controller.getPartnerState (id).readyToRecord; })
                                    && controller.record().isEmpty())) return;
        if (i == 1300) audio.rebuffer();
        if (! (i >= 140 && i < 180) && ! (i >= 670 && i < 910))
            while (sent <= i)
            {
                Block ramp;
                for (int j = 0; j < frames; ++j) ramp[j] = (sent * frames + j) / 524288.0f;
                std::array<uint8_t, audioBytes> pcm;
                packPcm24 (pcm.data(), ramp.data(), ramp.data(), frames);
                c::HeaderV2 h;
                h.session = sessionNumber; h.origin = h.linkSender = 2; h.seq = sent; h.firstFrame = sent * frames;
                h.streamEpoch = 1; h.rosterRevision = 1; h.frames = frames;
                h.flags = c::Flags::stereoPcm24; h.payloadBytes = audioBytes;
                audio.receiveV2 (h, plugin.payload.data(), i * 2500000ULL);
                h.kind = c::Kind::rawAudio; h.payloadBytes = c::rawAudioBytes;
                audio.receiveRaw (h, { { c::RawKey { 1, request } }, pcm.data() });
                ++sent;
            }
        room.render();
    }
    controller.stopTransport();
    expect (! controller.isRecording() && ! controller.isPlaying());
    if (! require (until ([&] { return ! controller.getSession().findTrack (id)->clips.empty(); }))) return;
    const int length = (end - start) * frames;
    const auto q = controller.getTakeQuality (id);
    expect (audio.getStats().underruns >= 2 && q.frames == length && ! q.silentFrames && ! q.concealedFrames && ! q.playoutSilentFrames);
    expect (matchesTake (controller, room.mic, 0, 0, 1, length, [] (int, int) { return 0.0625f; }));
    auto wav = st::audio::openWave (controller.getSession().findTrack (id)->clips.front().file);
    juce::AudioBuffer<float> samples (2, length);
    if (! require (wav && wav->lengthInSamples == length && wav->read (&samples, 0, length, 0, true, true))) return;
    bool ordered = true;
    for (int i = 1; i < length; ++i)
        ordered &= std::abs ((samples.getSample (0, i) - samples.getSample (0, i - 1)) * 524288 - 1) <= 0.125f;
    expect (ordered && samples.getSample (0, 0) > 0.01f && samples.getSample (0, length - 1) > 0.50f);
}

void CollabStudioTests::retryTake (bool relay)
{
    beginTest (relay ? "recover raw on a lost relay downlink, stop then close the window"
                     : "recover random 0.5% and ten consecutive raw packets, stop then immediately record again");
    std::set<uint32_t> missing;
    juce::Random random (19381);
    for (uint32_t n = 40; n < 332; ++n) if (random.nextInt (200) == 0) missing.insert (n);
    for (uint32_t n = 336; n < 346; ++n) missing.insert (n);
    const auto count = missing.size();
    std::atomic<int> dropped { 0 };
    DelayedRosterAcks proxy;
    proxy.drop = [&] (const c::HeaderV2& h)
    {
        if (h.kind != c::Kind::rawAudio || ! missing.erase (h.seq)) return false;
        ++dropped;
        return true;
    };
    V2Service service;
    service.firstGuestProxy = [&] (int h, int g) { return proxy.start (h, g); };
    RecordingRoom room (service);
    V2Fixture singer (service), host (service);
    const uint32_t source = relay ? 3 : 2;
    NativeStream stream (room, singer, source);
    if (relay)
    {
        if (! require (createRoom (host))) return;
        room.host.session->joinRoom ("0842", "First");
        if (! require (room.host.people (2))) return;
        singer.session->joinRoom ("0842", "Second");
    }
    else if (! require (room.join (singer))) return;
    auto& controller = room.controller;
    if (! require (until ([&] { return readyToArm (controller, source); }))) return;
    room.render();
    const auto id = trackFor (controller, source);
    controller.setRecArm (room.mic, true);
    controller.setRecArm (id, true);
    if (! require (until ([&] { return singer.engine.getCollab().rawTicket() != 0; }) && stream.pump (8)
                  && until ([&] { return controller.getPartnerState (id).readyToRecord; }))) return;
    if (! require (controller.record().isEmpty() && stream.pump (80, true, false, true))) return;
    expectEquals ((size_t) dropped.load(), count);
    controller.stopTransport();
    expect (! controller.isRecording() && ! controller.isPlaying());
    if (relay) controller.windowClosed();
    else
    {
        if (! require (controller.record().isEmpty() && stream.pump (12, true, false, true))) return;
        controller.stop();
    }
    const auto stats = Access::transport (*room.host.session).getRawStats();
    expect (stats.nackRequests > 0 && stats.recovered == count);
    expect (Access::transport (*singer.session).getRawStats().resent >= count);
    if (relay) expect (Access::transport (*host.session).getRawStats().nackRequests > 0);
    constexpr int first = 80 * 4 * frames;
    for (int i = 0; i < (relay ? 1 : 2); ++i)
    {
        const int length = i ? 12 * 4 * frames : first;
        expect (matchesTake (controller, room.mic, i, i * first, 1, length, [] (int, int) { return 0.0625f; }));
        expect (matchesTake (controller, id, i, i * first, 2, length,
                             [&] (int ch, int n) { return stream.expected[ch][i * first + n]; }), "including the last 100 ms");
    }
    const auto q = controller.getTakeQuality (id);
    expect (! q.silentFrames && ! q.concealedFrames && ! q.playoutSilentFrames);
}

void CollabStudioTests::nativeTake()
{
    beginTest ("two live engines: block the whole take until real raw playback, compare both PCM24 WAVs sample by sample");
    V2Service service;
    RecordingRoom room (service);
    V2Fixture guest (service);
    NativeStream stream (room, guest);
    if (! require (room.join (guest))) return;
    auto& controller = room.controller;
    const auto id = trackFor (controller, 2);
    const auto peers = room.directory.peers();
    expect (peers.size() == 1 && peers[0].nickname == "Singer" && ! peers[0].web && peers[0].connected
            && peers[0].streamEpoch == 1 && peers[0].connection != 0);
    controller.setRecArm (room.mic, true);
    controller.setRecArm (id, true);
    const auto handle = room.handle();
    expect (handle && controller.getPartnerState (id).armRequested);
    st::RecordingBlock reason {};
    expect (controller.record (&reason).isNotEmpty() && reason == st::RecordingBlock::partnerNotReady);
    if (! require (room.authorised (guest))) return;
    expect (until ([&] { return controller.getPartnerState (id).status == Status::buffering; }));
    expect (controller.record (&reason).isNotEmpty() && reason == st::RecordingBlock::partnerNotReady);
    expect (room.host.directory.file.findChildFiles (juce::File::findFiles, true, "*.wav").isEmpty());

    DirectoryListener listener (room.directory);
    struct SessionChanges final : juce::ChangeListener
    {
        int count = 0;
        void changeListenerCallback (juce::ChangeBroadcaster*) override { ++count; }
    } updates;
    room.host.session->addChangeListener (&updates);
    // The controller also synchronises immediately on arm. Let the first
    // notification of that transition arrive before checking for duplicates.
    const bool initial = until ([&] { return updates.count >= 1; });
    const auto baseline = listener.changes;
    const bool notified = until ([&] { return updates.count >= 3; });
    room.host.session->removeChangeListener (&updates);
    expect (initial && notified && listener.changes == baseline, "periodic updates must not rebroadcast unchanged Studio data");
    if (! require (stream.pump (8))) return;
    if (! require (until ([&] { return controller.getPartnerState (id).readyToRecord; }))) return;
    expect (room.directory.state (2, handle).status == Status::receiving);
    // The controller publishes the metered input when the ready notification arrives.
    if (! require (stream.pump (1))) return;
    expect (room.host.engine.readCollabMeter (0).left > 0.6f && stream.effect->processCount > 0);
    const auto rightPeak = controller.readInputLevel (id, 1);
    expect (controller.readInputLevel (id, 0) > 0.18f && rightPeak > 0.10f && rightPeak < 0.13f);

    constexpr int origin = 12345, batches = 12, count = batches * 4 * frames;
    controller.setPlayhead (origin);
    if (! require (controller.record().isEmpty() && controller.isRecording())) return;
#if defined (_DEBUG)
    const auto previous = _CrtSetAllocHook (allocationHook);
#endif
    const bool delivered = stream.pump (batches, true);
#if defined (_DEBUG)
    _CrtSetAllocHook (previous);
    expectEquals (stream.measuredCalls, 0u, "CRT allocation, reallocation or free during recording callbacks");
#endif
    controller.stop();
    if (! require (delivered && (int) stream.expected[0].size() == count)) return;
    expect (matchesTake (controller, id, 0, origin, 2, count, [&] (int ch, int n) { return stream.expected[ch][n]; }),
            "stereo raw-only reference");
    expect (matchesTake (controller, room.mic, 0, origin, 1, count, [] (int, int) { return 0.0625f; }), "local microphone");
    const auto quality = controller.getTakeQuality (id);
    expect (quality.frames == count && ! quality.silentFrames && ! quality.concealedFrames && ! quality.playoutSilentFrames);
    expect (listener.stable);

    beginTest ("one take: short raw loss keeps receiving, extended loss counts zero padding, departure pads only the remote WAV");
    if (! require (controller.record().isEmpty())) return;
    if (! require (stream.pump (3) && stream.pump (1, false, true) && stream.pump (4))) return;
    expect (room.directory.state (2, handle).missingFrames == 0 && controller.getTakeQuality (id).concealedFrames == 0);
    // Keep the original spacing of both losses. Observe the first at D,
    // while the second burst is still inside the retry window.
    if (! require (stream.pump (10, false, true) && stream.pump (90))) return;
    const auto shortLoss = room.directory.state (2, handle);
    expect (shortLoss.status == Status::receiving && shortLoss.missingFrames == 480 && shortLoss.concealedFrames == 480
            && shortLoss.latePackets == 0 && shortLoss.lossPercent > 0 && shortLoss.longestGapMs == 10.0);
    expect (until ([&] { return controller.getPartnerState (id).concealedFrames == 480; }));
    expect (controller.getPartnerState (id).armed && controller.getTakeQuality (id).concealedFrames == 480);
    if (! require (stream.pump (16))) return;
    expect (until ([&] { return controller.getTakeQuality (id).playoutSilentFrames > 1900; }));
    const auto during = controller.getTakeQuality (id);
    expectEquals (during.concealedFrames, uint64_t (480 + 2880));
    // The device clock correction can consume one extra device frame across
    // this 100 ms wire burst. Compare the actual device counts exactly below.
    expect (std::abs ((int) during.playoutSilentFrames - 1920) <= 1, juce::String (during.playoutSilentFrames));
    expectEquals (during.silentFrames, uint64_t (0));
    const auto longLoss = room.directory.state (2, handle);
    expectEquals (during.concealedFrames + during.playoutSilentFrames, longLoss.missingFrames);
    expectEquals (during.concealedFrames, longLoss.concealedFrames);
    expectEquals (during.playoutSilentFrames, longLoss.missingFrames - longLoss.concealedFrames);
    expect (controller.isRecording() && listener.stable);
    guest.session->leave();
    if (! require (until ([&] { return controller.getPartnerState (id).status == Status::disconnected; }))) return;
    expect (room.directory.state (2, handle).status == Status::disconnected && controller.isRecording());
    for (int n = 0; n < 10; ++n) room.render();
    controller.stop();
    const auto final = controller.getTakeQuality (id);
    constexpr int total = 124 * 4 * frames + 10 * frames;
    expect (final.frames == total && final.silentFrames == 10 * frames && final.longestGapFrames == 10 * frames
            && final.concealedFrames == during.concealedFrames && final.playoutSilentFrames == during.playoutSilentFrames);
    expect (matchesTake (controller, room.mic, 1, origin + count, 1, total, [] (int, int) { return 0.0625f; }));
    const auto* track = controller.getSession().findTrack (id);
    if (! require (track && track->clips.size() == 2)) return;
    auto wav = st::audio::openWave (track->clips.back().file);
    juce::AudioBuffer<float> data (2, total);
    if (! require (wav && wav->lengthInSamples == total && wav->read (&data, 0, total, 0, true, true))) return;
    expect (data.getMagnitude (0, total - 10 * frames, 10 * frames) == 0
            && data.getMagnitude (1, total - 10 * frames, 10 * frames) == 0);
    expect (data.getMagnitude (0, total - 20 * frames, 10 * frames) > 0.18f);
}

void CollabStudioTests::rosterChanges (uint32_t source, bool consecutive)
{
    if (consecutive)
        beginTest (source == 1 ? "guest records host across consecutive rosters and late ACKs on join and rejoin"
                 : source == 2 ? "host records guest across consecutive rosters and late ACKs on join and rejoin"
                               : "guest records guest across consecutive rosters and late ACKs at the relay");
    else
        beginTest (source == 1 ? "guest records host through another guest joining, restarting and leaving"
                 : source == 2 ? "host records guest through another guest joining, restarting and leaving"
                               : "guest records guest as the relay restarts its own stream and links ACK separately");
    DelayedRosterAcks acks;
    V2Service service;
    if (consecutive) service.firstGuestProxy = [&] (int h, int g) { return acks.start (h, g); };
    RecordingRoom room (service);
    V2Fixture singer (service), relay (service);
    NativeStream stream (room, singer, source);
    auto& recorder = room.host;
    auto& host = source == 1 ? singer : source == 2 ? recorder : relay;
    auto& guest = source == 2 ? singer : recorder;
    if (! require (createRoom (host))) return;
    guest.session->joinRoom ("0842", "First");
    if (! require (guest.people (2))) return;
    if (source == 3) singer.session->joinRoom ("0842", "Second");
    auto& controller = room.controller;
    if (! require (until ([&] { return readyToArm (controller, source); }))) return;
    // A guest attaches with the host slot already present. Consume attach's
    // rebuffer before the first reference packet, as a running device would.
    room.render();
    const auto id = trackFor (controller, source);
    controller.setRecArm (id, true);
    auto& receiver = Access::transport (*recorder.session);
    auto& upstream = Access::transport (*host.session);
    auto& downstream = Access::transport (*guest.session);
    if (! require (until ([&] { return receiver.getRawPeer (source).status == RawStatus::approved
                                     && singer.engine.getCollab().rawTicket(); }))) return;
    const auto request = receiver.getRawPeer (source);
    if (! require (stream.pump (8) && until ([&] { return controller.getPartnerState (id).readyToRecord; })
                  && controller.record().isEmpty())) return;

    // Publish the host table first, as in CollabSession. The guest worker sees
    // the roster on UDP, but cannot ACK it until its audio table is installed.
    auto roster = Access::roster (*host.session);
    const auto publish = [&]
    {
        ++roster.revision;
        host.engine.getCollab().applyRoster (roster, 1);
        upstream.updateRoster (roster);
        if (source == 3)
        {
            singer.engine.getCollab().applyRoster (roster, 3);
            if (! waitForTransport ([&] { return upstream.getStats (3).rosterRevision == roster.revision; })) return false;
        }
        return true;
    };
    const auto change = [&] (uint32_t changed, uint32_t epoch)
    {
        const auto prior = roster.revision;
        if (! publish() || ! waitForTransport ([&] { return downstream.getRawPeer (changed).sourceEpoch == epoch; })) return false;
        if (! stream.pump (12, true)) return false; // 120 ms, twice the PLC limit
        expect (upstream.getStats (2).rosterRevision == prior && downstream.getStats (1).rosterRevision == prior);
        expect (receiver.getRawPeer (source) == request && controller.isRecording());
        guest.engine.getCollab().applyRoster (roster, 2);
        return waitForTransport ([&] { return upstream.getStats (2).rosterRevision == roster.revision; })
            && stream.pump (6, true);
    };
    const auto consecutiveChanges = [&] (uint32_t joining)
    {
        const auto prior = roster.revision;
        acks.allowThrough = prior;
        if (source == 3) ++roster.members[0].streamEpoch;
        else
        {
            roster.members[2] = collabtest::rosterFor ({ 1, 2, joining }).members[2];
            roster.members[2].state = c::ConnectionState::connecting;
            roster.memberCount = 3;
        }
        if (! publish()) return false;
        guest.engine.getCollab().applyRoster (roster, 2);
        if (! waitForTransport ([&] { return acks.held == prior + 1; }) || ! stream.pump (10, true)) return false;

        // The room is full for a relay. Change the host's device information
        // twice, leaving both endpoints of the recorded stream untouched.
        if (source == 3) roster.members[0].inputLatencyUs += 1000;
        else roster.members[2].state = c::ConnectionState::connected;
        if (! publish() || ! waitForTransport ([&] { return acks.offered == prior + 2; })) return false;
        acks.allowThrough = prior + 1;
        if (! waitForTransport ([&] { return acks.released == prior + 1; })) return false;
        // Uplink carries the intermediate revision while the host has already
        // superseded it. Its late ACK must not advance the host's link.
        if (! stream.pump (source == 2 ? 15 : 5, true)) return false;
        expect (upstream.getStats (2).rosterRevision == prior && downstream.getStats (1).rosterRevision == prior + 1);
        expectEquals (acks.lastRaw.load(), source == 2 ? prior + 1 : prior);
        guest.engine.getCollab().applyRoster (roster, 2);
        if (! waitForTransport ([&] { return acks.held == prior + 2; })) return false;
        // Downlink still carries the original revision, now two behind.
        if (! stream.pump (source == 2 ? 5 : 15, true)) return false;
        expect (upstream.getStats (2).rosterRevision == prior && downstream.getStats (1).rosterRevision == prior + 2);
        expectEquals (acks.lastRaw.load(), source == 2 ? prior + 2 : prior);
        expect (receiver.getRawPeer (source) == request && controller.isRecording());
        acks.allowThrough = UINT32_MAX;
        return waitForTransport ([&] { return upstream.getStats (2).rosterRevision == roster.revision; })
            && stream.pump (6, true);
    };
    if (consecutive)
    {
        if (! require (consecutiveChanges (3))) return;
        if (source != 3)
        {
            roster.memberCount = 2;
            if (! require (change (3, 0) && consecutiveChanges (4))) return;
        }
        expectEquals (acks.lastRaw.load(), roster.revision);
    }
    else if (source == 3)
    {
        ++roster.members[0].streamEpoch;
        if (! require (change (1, roster.members[0].streamEpoch))) return;
    }
    else
    {
        roster.members[2] = collabtest::rosterFor ({ 1, 2, 3 }).members[2];
        roster.memberCount = 3;
        if (! require (change (3, 1))) return;
        ++roster.members[2].streamEpoch;
        if (! require (change (3, 2))) return;
        roster.memberCount = 2;
        if (! require (change (3, 0))) return;
    }
    controller.stop();
    if (source == 3)
    {
        expectEquals (upstream.getRawStats().relayed, stream.rawSent);
        expectEquals (upstream.getRawStats().delivered, uint64_t (0));
        expectEquals (upstream.getRawStats().droppedOutput, uint64_t (0));
    }
    const auto count = (int) stream.expected[0].size();
    const auto q = controller.getTakeQuality (id);
    expect (q.frames == count && ! q.silentFrames && ! q.playoutSilentFrames && ! q.concealedFrames);
    expect (matchesTake (controller, id, 0, 0, 2, count, [&] (int ch, int n) { return stream.expected[ch][n]; }));
    expectEquals (receiver.getRawStats().delivered, stream.rawSent);
    expectEquals (Access::transport (*singer.session).getRawStats().droppedOutput, uint64_t (0));
}

void CollabStudioTests::restartAndStop()
{
    beginTest ("sender restarts: preserve the binding and arm support through recovery and record with the Studio handle");
    V2Service service;
    RecordingRoom room (service);
    V2Fixture guest (service);
    NativeStream stream (room, guest);
    if (! require (room.join (guest))) return;
    auto& controller = room.controller;
    const auto id = trackFor (controller, 2);
    const auto initial = room.directory.peers().front().connection;
    DirectoryListener listener (room.directory);
    controller.setRecArm (id, true);
    const auto handle = room.handle();
    if (! require (room.authorised (guest) && stream.pump (7)
                  && until ([&] { return controller.getPartnerState (id).readyToRecord; }))) return;
    const auto prior = room.host.session->getPartnerRawState (2, handle);
    guest.engine.prepare (96000, frames);
    if (! require (until ([&] { return controller.getPartnerState (id).status == Status::recovering; }))) return;
    expect (controller.recordingBlock() == st::RecordingBlock::partnerNotReady);
    expect (room.directory.state (2, handle).streamEpoch == 2);
    if (! require (until ([&]
    {
        const auto state = room.host.session->getPartnerRawState (2, handle);
        return state.status == RawStatus::approved && state.requestId != prior.requestId && guest.engine.getCollab().rawTicket();
    }))) return;
    Block mic; mic.fill (0.125f);
    const float* input[] { mic.data(), mic.data() };
    for (uint64_t batch = 1; batch <= 10; ++batch)
    {
        for (int i = 0; i < 8; ++i) guest.engine.renderBlock (input, 2, stream.output.getArrayOfWritePointers(), 2, frames);
        if (! require (until ([&] { return room.host.engine.getCollab().getStats().received >= batch * 4; }))) return;
        for (int i = 0; i < 4; ++i) room.render();
        if (batch == 7)
        {
            if (! require (until ([&] { return controller.getPartnerState (id).readyToRecord; }))) return;
            expect (controller.record().isEmpty());
        }
    }
    controller.stop();
    expect (room.handle() == handle && listener.stable && room.directory.peers().front().connection == initial);
    expect (matchesTake (controller, id, 0, 0, 2, 12 * frames, [] (int, int) { return 0.125f; }));

    beginTest ("disarm, cancel before saving, window close and a closed room leave no live or reusable request");
    const auto stopped = [&] (uint64_t old)
    {
        return room.directory.state (2, old).status == Status::disconnected
            && until ([&] { return guest.engine.getCollab().rawTicket() == 0; });
    };
    controller.setRecArm (id, false);
    expect (stopped (handle));
    controller.setRecArm (id, true);
    if (! require (room.authorised (guest))) return;
    auto next = room.handle();
    expect (next != handle && room.directory.state (2, handle).status == Status::disconnected);
    room.directory.stop (2, handle);
    expect (room.handle() == next && room.directory.state (2, next).status == Status::buffering);
    controller.cancelPartnerRequests();
    expect (stopped (next));
    controller.setRecArm (id, true);
    if (! require (room.authorised (guest))) return;
    next = room.handle();
    controller.windowClosed();
    expect (stopped (next));
    controller.windowOpened();
    expect (! controller.getPartnerState (id).armRequested);
    controller.setRecArm (id, true);
    if (! require (room.authorised (guest))) return;
    next = room.handle();
    room.host.session->leave();
    expect (stopped (next) && room.directory.peers().empty());
    expect (until ([&] { return controller.getPartnerState (id).status == Status::disconnected; }));
    expect (until ([&] { return Access::current (*guest.session).state == State::off; }));
    if (! require (createRoom (room.host))) return;
    guest.session->joinRoom ("0842", "Singer");
    if (! require (until ([&] { return readyToArm (controller, 3); }))) return;
    expect (room.directory.peers().front().connection != initial && ! controller.getPartnerState (id).armRequested);
}

void CollabStudioTests::webTake()
{
    beginTest ("a web guest records as mono PCM16 through the local tap without a new packet to the browser");
    V2Service service;
    RecordingRoom room (service);
    auto& host = room.host;
    if (! require (createRoom (host))) return;
    host.session->createWebInvite();
    if (! require (until ([&] { return Access::current (*host.session).inviteGeneration != 0; }))) return;
    const auto request = service.pending ("Browser");
    if (! require (until ([&] { return Access::current (*host.session).webRequestCount == 1; }))) return;
    host.session->acceptWebRequest (request);
    auto& controller = room.controller;
    if (! require (until ([&] { return readyToArm (controller, 2); }))) return;
    const auto id = trackFor (controller, 2);
    const auto peer = room.directory.peers().front();
    expect (peer.web && peer.support == Status::readyToArm);
    controller.setRecArm (id, true);
    expect (room.directory.state (2, room.handle()).status == Status::buffering);
    const auto generation = Access::webConnection (*host.session).generation;
    NominalPcm reference;
    for (uint32_t i = 0; i < 84; ++i)
    {
        Block mono;
        for (int j = 0; j < frames; ++j)
            mono[(size_t) j] = 0.31f * (float) std::sin (0.059 * (i * frames + j));
        host.web->sendTestAudio (generation, i, mono.data());
        std::array<uint8_t, c::monoPcm16Bytes> pcm;
        packPcm16 (pcm.data(), mono.data(), frames);
        reference.append (pcm.data(), true);
    }
    if (! require (until ([&] { return host.engine.getCollab().getStats().received == 84; }))) return;
    for (int n = 0; n < 16; ++n) room.render();
    if (! require (until ([&] { return controller.getPartnerState (id).readyToRecord; }))) return;
    if (! require (controller.record().isEmpty())) return;
    for (int n = 0; n < 12; ++n) room.render();
    controller.stop();
    // Web starts from a 100 ms target. Record after 16 device blocks.
    constexpr int start = 84 * frames - (4800 + frames + frames / 2) + 16 * frames;
    expect (matchesTake (controller, id, 0, 0, 1, 12 * frames, [&] (int, int n) { return reference.samples[0][start + n]; }));
    const auto q = controller.getTakeQuality (id);
    expect (q.frames == 12 * frames && ! q.silentFrames && ! q.concealedFrames && ! q.playoutSilentFrames);
    controller.readInputLevel (id, 0);
    Block level;
    level.fill (0.125f);
    host.web->sendTestAudio (generation, 84, level.data());
    if (! require (until ([&] { return host.engine.getCollab().getStats().received == 85; }))) return;
    room.render();
    expect (std::abs (controller.readInputLevel (id, 0) - 0.125f) < 0.0001f && controller.readInputLevel (id, 1) == 0);
    controller.setRecArm (id, false);
    expectEquals (host.web->rawPackets.load(), 0);
}

void CollabStudioTests::application()
{
    beginTest ("MainComponent connects a lazy Studio window, detaches and destroys it with an armed guest, observer gets no raw");
    V2Service service;
    V2Fixture host (service), guest (service), observer (service);
    MixDocument doc (host.engine);
    doc.applyToEngine();
    host.settings.setMicMuteHotkey ({}); host.settings.setFxMuteHotkey ({}); host.settings.setWindowHotkey ({});
    host.settings.setRecordingOptions ({ recording::Format::wav, 320, host.directory.file.getFullPathName().toStdString() });
    ObsPluginActions obs;
    obs.roots = [path = host.directory.file] { return ObsPluginInstaller::Roots { path, path, path, [] { return false; }, {} }; };
    obs.elevate = [] (juce::String&) { return ObsPluginInstaller::Result::needsElevation; };
    {
        livemix::MainComponent main (doc, host.settings, obs);
        main.setCollabSession (host.session.get());
        if (! require (createRoom (host))) return;
        guest.session->joinRoom ("0842", "Guest");
        if (! require (until ([&] { return host.session->getStudioPeers().size() == 1; }))) return;
        auto& controller = main.getStudioWindow().getController();
        controller.windowOpened();
        if (! require (until ([&] { return readyToArm (controller, 2); }))) return;
        const auto id = trackFor (controller, 2);
        controller.setRecArm (id, true);
        if (! require (until ([&] { return guest.engine.getCollab().rawTicket() != 0; }))) return;
        observer.session->joinRoom ("0842", "Observer");
        if (! require (until ([&]
        {
            const auto peers = observer.session->getStudioPeers();
            return peers.size() == 2 && peers[1].support == RawStatus::available && readyToArm (controller, 3);
        }))) return;
        expect (controller.getPartnerState (id).armRequested && ! controller.getPartnerState (trackFor (controller, 3)).armRequested);
        Block tone; tone.fill (0.2f);
        auto& audio = guest.engine.getCollab();
        for (int n = 0; n < 16; ++n)
            audio.pushLocal (tone.data(), tone.data(), frames, { audio.rawTicket(), tone.data(), tone.data() });
        if (! require (until ([&] { return observer.engine.getCollab().getStats (1).received >= 12
            && Access::transport (*host.session).getRawStats().delivered >= 12; }))) return;
        const auto sources = observer.engine.getCollab().renderSources (frames);
        expect (sources.remote[1].connected && ! sources.raw[1].available && ! sources.raw[1].left
                && Access::transport (*observer.session).getRawStats().delivered == 0);
        beginTest ("application shutdown joins a stopped partner take before saving and disconnecting");
        const auto file = host.directory.file.getChildFile ("shutdown.lmrec");
        if (! require (controller.saveAs (file).wasOk())) return;
        juce::AudioBuffer<float> output (2, frames);
        const auto run = [&] (int n)
        {
            for (int i = 0; i < n; ++i) host.engine.renderBlock (nullptr, 0, output.getArrayOfWritePointers(), 2, frames);
        };
        run (1);
        for (int n = 0; n < 64; ++n)
            audio.pushLocal (tone.data(), tone.data(), frames, { audio.rawTicket(), tone.data(), tone.data() });
        if (! require (until ([&] { return Access::transport (*host.session).getRawStats().delivered >= 80; }))) return;
        for (int batch = 0; batch < 8; ++batch)
        {
            run (4);
            for (int n = 0; n < 4; ++n)
                audio.pushLocal (tone.data(), tone.data(), frames, { audio.rawTicket(), tone.data(), tone.data() });
            if (! require (waitForTransport ([&] { return Access::transport (*host.session).getRawStats().delivered
                                                         >= (uint64_t) (84 + batch * 4); }))) return;
        }
        if (! require (until ([&] { return controller.getPartnerState (id).readyToRecord; }) && controller.record().isEmpty())) return;
        run (4);
        controller.stopTransport();
        main.saveRecordingIfDirty();
        st::Session saved;
        if (! require (st::SessionFile::load (file, saved).wasOk() && saved.findTrack (id)
                       && saved.findTrack (id)->clips.size() == 1)) return;
        const auto& take = saved.findTrack (id)->clips.front();
        auto wav = st::audio::openWave (take.file);
        juce::AudioBuffer<float> samples (2, 4 * frames);
        expect (wav && wav->lengthInSamples == 4 * frames && wav->read (&samples, 0, 4 * frames, 0, true, true)
                && samples.getSample (0, 4 * frames - 1) > 0.19f && ! controller.getTakeQuality (id).silentFrames);
        main.setCollabSession (nullptr);
        expect (until ([&] { return audio.rawTicket() == 0; }));
        main.setCollabSession (host.session.get());
        if (! require (readyToArm (controller, 2))) return;
        controller.setRecArm (id, true);
        expect (until ([&] { return audio.rawTicket() != 0; }));
    }
    expect (until ([&] { return guest.engine.getCollab().rawTicket() == 0; }));
}
}
}
