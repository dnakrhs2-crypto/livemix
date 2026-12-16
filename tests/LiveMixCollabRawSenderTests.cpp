#include "CollabTransport.h"
#include "MixEngine.h"
#include "TestGainPlugin.h"
#include "livemix017/r5/RecorderChecks.h"
#include <cmath>

namespace gocue::tests
{
using namespace livemix;
using namespace livemix::collab;
namespace c = livemix::collab::contracts;
namespace
{
using Pcm = std::array<uint8_t, audioBytes>;
using Packet = std::array<uint8_t, headerBytes + audioBytes>;

// Reference the original stereo converter on the entire input, independent of
// FIFO, callback boundaries, ticket transitions and packetFill.
std::vector<Packet> reference (const std::vector<float>& input, int rate, uint32_t wire)
{
    int count = (int) input.size();
    std::vector<float> source ((size_t) count * 2), converted ((size_t) count * 4);
    for (size_t i = 0; i < input.size(); ++i) { source[i * 2] = input[i]; source[i * 2 + 1] = -input[i]; }
    if ((uint32_t) rate == wire) converted = source;
    else
    {
        std::vector<double> storage ((lm_asrc_size (2) + 7) / 8);
        auto* a = reinterpret_cast<lm_asrc*> (storage.data());
        lm_asrc_init (a, 2, rate, wire);
        int used = 0;
        count = lm_asrc_process (a, source.data(), count, &used, converted.data(), count * 2);
    }
    std::vector<Packet> result ((size_t) count / 120);
    for (size_t n = 0; n < result.size(); ++n)
    {
        std::array<float, 120> l, r;
        for (size_t i = 0; i < 120; ++i) { l[i] = converted[n * 240 + i * 2]; r[i] = converted[n * 240 + i * 2 + 1]; }
        Pcm pcm; packPcm24 (pcm.data(), l.data(), r.data(), 120);
        Header h; h.seq = (uint32_t) n; h.firstFrame = n * 120; h.frames = 120; h.payloadBytes = 720;
        writePacket (result[n].data(), result[n].size(), h, pcm.data());
    }
    return result;
}

struct TonePlugin final : TestGainPlugin
{
    explicit TonePlugin (int hz) : TestGainPlugin (0), frequency (hz) {}
    void processBlock (juce::AudioBuffer<float>& b, juce::MidiBuffer&) override
    {
        ++processCount;
        for (int i = 0; i < b.getNumSamples(); ++i)
        {
            const auto v = 0.7f * (float) std::sin (juce::MathConstants<double>::twoPi * frequency * frame++ / 48000.0);
            for (int ch = 0; ch < b.getNumChannels(); ++ch) b.setSample (ch, i, v);
        }
    }
    int frequency, frame = 0;
};
}
class LiveMixCollabRawSenderTests : public juce::UnitTest
{
public:
    LiveMixCollabRawSenderTests() : UnitTest ("LiveMix Collab raw sender", "LiveMix") {}
    void runTest() override
    {
        const c::RawKeys one {{ { 2, 7 }, {} }}, two {{ { 1, 8 }, { 2, 7 } }};
        for (int rate : { 44100, 48000, 96000 })
            for (uint32_t wire : { 44100u, 48000u })
            {
                beginTest ("whole-input byte oracle and paired clock " + juce::String (rate) + " to " + juce::String (wire));
                std::vector<float> left (12288), right (left.size());
                for (size_t i = 0; i < left.size(); ++i)
                {
                    left[i] = ((int) ((i * 71) % 1021) - 510) / 1024.0f;
                    right[i] = -left[i];
                }
                const auto want = reference (left, rate, wire);
                for (int block : { 32, 64, 120, 128, 256, 512, 1024, 2048, 17, 119, 121, 257 })
                {
                    CollabSender sender; sender.prepare (rate, block, wire);
                    for (bool active : { false, true })
                    {
                        sender.resetSession();
                        if (active) sender.setRawRequests (one);
                        bool exact = true; size_t packets = 0, rawPackets = 0;
                        for (int offset = 0; offset < (int) left.size(); offset += block)
                        {
                            const int count = std::min (block, (int) left.size() - offset);
                            sender.push (left.data() + offset, right.data() + offset, count,
                                         { sender.rawTicket(), left.data() + offset, right.data() + offset });
                            sender.drainPaired ([&] (const Header& h, const uint8_t* p, const c::RawAudioView& v)
                            {
                                Packet bytes;
                                exact &= writePacket (bytes.data(), bytes.size(), h, p) == bytes.size()
                                    && packets < want.size() && bytes == want[packets];
                                if (v.pcm)
                                {
                                    ++rawPackets;
                                    exact &= v.keys == one && std::equal (p, p + 720, v.pcm);
                                }
                                ++packets;
                            });
                        }
                        expect (exact && packets == want.size() && rawPackets == (active ? packets : 0) && sender.getOverruns() == 0,
                                "block " + juce::String (block) + (active ? " active" : " idle"));
                    }
                }

                beginTest ("FIFO, partial packet and FIR before the first and second request " + juce::String (rate) + " to " + juce::String (wire));
                CollabSender sender; sender.prepare (rate, 2048, wire);
                std::array<float, 2048> loud; loud.fill (0.875f);
                sender.push (loud.data(), loud.data(), 119);
                sender.drain ([] (const auto&, auto) {});
                sender.push (loud.data(), loud.data(), 257);
                sender.setRawRequests (one);
                const auto ticket = sender.rawTicket();
                sender.push (nullptr, nullptr, 2048, { ticket, nullptr, nullptr });
                bool clean = true;
                unsigned first = 0, second = 0;
                const auto sink = [&] (const Header&, const uint8_t*, const c::RawAudioView& v)
                {
                    if (! v.pcm) return;
                    if (v.keys[0].requesterId == 1) ++second;
                    else ++first;
                    clean &= std::all_of (v.pcm, v.pcm + 720, [] (auto b) { return b == 0; });
                };
                sender.drainPaired (sink);
                expect (clean && first > 3 && ! second);
                sender.push (nullptr, nullptr, 257, { ticket, loud.data(), loud.data() });
                sender.setRawRequests (two);
                // This callback already captured its ticket before the new request.
                sender.push (nullptr, nullptr, 119, { ticket, loud.data(), loud.data() });
                sender.push (nullptr, nullptr, 2048, { sender.rawTicket(), nullptr, nullptr });
                bool oldContinues = false;
                sender.drainPaired ([&] (const auto& h, auto p, const auto& v)
                {
                    clean &= v.pcm && (v.keys == one || v.keys == two);
                    if (v.keys == two) sink (h, p, v);
                    else if (v.pcm) oldContinues |= std::any_of (v.pcm, v.pcm + 720, [] (auto b) { return b != 0; });
                });
                expect (clean && oldContinues && second > 3);
                sender.setRawRequests ({});
                sender.push (nullptr, nullptr, 2048);
                sender.drainPaired ([&] (const auto&, auto, const auto& v) { clean &= ! v.pcm; });
                expect (clean && sender.rawTicket() == 0);
            }

        beginTest ("pre-plugin PCM24 including unrouted stereo, mono, ON and mute ramps, playback and both Studio feeds");
        recording::checks::Temp files;
        MixEngine mix ("Local\\LiveMix.Raw." + juce::Uuid().toString());
        MixSession session; session.addChannel(); session.addChannel();
        auto& mono = session.channels[0]; auto& pair = session.channels[1];
        mono.pan = 1; pair.inputFirst = 1; pair.stereo = true; pair.output = { false, true, 2 };
        mix.applySession (session); mix.prepare (48000, 120);
        auto channel = std::make_unique<TonePlugin> (967), master = std::make_unique<TonePlugin> (1481);
        auto* ch = channel.get(); auto* bus = master.get();
        mix.getChannelChain (mono.id)->addPlugin (std::move (channel));
        mix.getMasterChain().addPlugin (std::move (master));
        CollabTransport transport;
        auto& audio = mix.getCollab(); audio.attach (transport); audio.setRawRequests (one);
        studio::Session take; take.tracks.resize (1); auto& clip = take.tracks[0].clips.emplace_back();
        clip.file = files.path.getChildFile ("playback.wav"); clip.fileChannels = 1; clip.fileLength = clip.length = 6000;
        {
            juce::WavAudioFormat format;
            std::unique_ptr<juce::OutputStream> stream (clip.file.createOutputStream());
            auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions().withNumChannels (1)
                .withBitsPerSample (24).withSampleRate (48000));
            juce::AudioBuffer<float> wav (1, 6000);
            std::fill_n (wav.getWritePointer (0), 6000, 0.25f);
            expect (writer && writer->writeFromAudioSampleBuffer (wav, 0, 6000));
        }
        auto& studioEngine = mix.getStudio();
        studioEngine.setSession (take); studioEngine.setCollabSource (studio::StudioEngine::CollabSource::plugin);
        expect (studioEngine.play (0));
        juce::AudioBuffer<float> in (3, 120), out (4, 120), referenceMic (2, 120);
        float levels[] { 1, 1 };
        bool exact = true, different = false, heardPlayback = false;
        int packets = 0;
        for (int block = 0; block < 36; ++block)
        {
            if (block == 4 || block == 20) studioEngine.setCollabSource (studio::StudioEngine::CollabSource::raw);
            if (block == 13) studioEngine.setCollabSource (studio::StudioEngine::CollabSource::plugin);
            if (block == 30) { studioEngine.stop(); studioEngine.setCollabSource (std::nullopt); }
            const bool on = block < 8 || block >= 12;
            const bool muted = block >= 14 && block < 18;
            const bool all = block >= 20 && block < 24;
            mix.setChannelOn (mono.id, on); mix.setChannelMuted (pair.id, muted); mix.setAllChannelsMuted (all);
            in.clear(); referenceMic.clear();
            if (block >= 6 && block < 32)
                for (int i = 0; i < 120; ++i)
                {
                    in.setSample (0, i, 0.125f); in.setSample (1, i, (i - 60) / 256.0f); in.setSample (2, i, -0.375f);
                }
            for (int n = 0; n < 2; ++n)
            {
                const float target = ! all && (n ? ! muted : on) ? 1.0f : 0.0f;
                const float end = levels[n] + std::clamp (target - levels[n], -0.5f, 0.5f);
                for (int side = 0; side < 2; ++side)
                    referenceMic.addFromWithRamp (side, 0, in.getReadPointer (n ? side + 1 : 0), 120, levels[n], end);
                levels[n] = end;
            }
            Pcm expected; packPcm24 (expected.data(), referenceMic.getReadPointer (0), referenceMic.getReadPointer (1), 120);
            mix.renderBlock (in.getArrayOfReadPointers(), 3, out.getArrayOfWritePointers(), 4, 120);
            audio.drainPaired ([&] (const auto& h, const auto* ordinary, const c::RawAudioView& v)
            {
                exact &= h.seq == (uint32_t) block && v.pcm && v.keys == one && std::equal (expected.begin(), expected.end(), v.pcm);
                different |= ! std::equal (expected.begin(), expected.end(), ordinary);
                if (block == 5)
                {
                    std::array<float, 240> pcm; unpackPcm24 (ordinary, pcm.data(), 120);
                    heardPlayback = pcm.back() == 0.25f;
                }
                ++packets;
            });
        }
        expect (ch->processCount > 0 && bus->processCount > 0 && different && heardPlayback);
        expect (packets == 36 && exact);
    }
};
static LiveMixCollabRawSenderTests liveMixCollabRawSenderTests;
}
