#include "StudioEngine.h"
#include "StudioAudio.h"
#include "../CollabRawPlayout.h"
#include "../Localisation.h"
#include "../recording/RecordingTypes.h"
#include <juce_events/juce_events.h>
#include <array>

namespace gocue::livemix::studio
{
namespace
{
using Takes = std::vector<std::pair<juce::Uuid, Clip>>;

// The disk worker writes a bounded stereo mix in session frames. The callback only reads published
// frames and advances the read floor; until then the worker cannot recycle those ring positions.
class Playback final : private juce::Thread
{
public:
    Playback (const Session& s, const Takes& recording, Frames from, double ratio, int block)
        : Thread ("LiveMix Studio playback"), floor (from), ready (from),
          capacity (std::max (32768, 2 * (static_cast<int> (std::ceil (block * ratio)) + 2)))
    {
        const bool solo = std::any_of (s.tracks.begin(), s.tracks.end(), [] (const auto& t) { return t.solo; });
        for (const auto& t : s.tracks)
            if (! t.clips.empty() && t.clips.back().end() > from && ! t.mute && (! solo || t.solo)
                && std::none_of (recording.begin(), recording.end(), [&] (const auto& take) { return take.first == t.id; }))
            {
                readers.emplace_back (t);
                end = std::max (end, t.clips.back().end());
            }
        if (readers.empty()) return;
        ring.setSize (2, capacity);
        scratch.setSize (2, pageSize);
        while (fill()) {} // prime before publishing, including when the very first callback is offline
        if (ready.load() < end) startThread();
    }
    ~Playback() override { stopThread (-1); }

    bool render (juce::AudioBuffer<float>& out, Frames origin, Frames elapsed, double ratio, int n) noexcept
    {
        if (readers.empty()) return false;
        const Frames available = ready.load (std::memory_order_acquire);
        const auto position = [=] (int i) { return static_cast<double> (elapsed + i) * ratio; };
        const double first = position (0);
        if (origin + static_cast<Frames> (first) >= end) return false;
        out.clear (0, n);
        for (int ch = 0; ch < 2; ++ch)
        {
            const float* data = ring.getReadPointer (ch);
            float* dest = out.getWritePointer (ch);
            for (int i = 0; i < n; ++i)
            {
                const double pos = position (i);
                const auto whole = static_cast<Frames> (pos);
                const auto index = origin + whole;
                if (index >= available) break;
                const auto slot = static_cast<int> (index % capacity);
                const auto frac = static_cast<float> (pos - static_cast<double> (whole));
                const float a = data[slot];
                const float b = index + 1 < available ? data[(slot + 1) % capacity] : 0.0f;
                dest[i] = a + frac * (b - a);
            }
        }
        floor.store (origin + static_cast<Frames> (position (n)), std::memory_order_release);
        return true;
    }
private:
    bool fill()
    {
        const auto consumed = floor.load (std::memory_order_acquire);
        const auto first = std::max (ready.load (std::memory_order_relaxed), consumed);
        const auto slot = static_cast<int> (first % capacity);
        const int n = static_cast<int> (std::min<Frames> ({ end - first, capacity - (first - consumed),
                                                            capacity - slot, pageSize }));
        if (n <= 0) return false;
        scratch.clear (0, n);
        for (auto& reader : readers) reader.add (first, n, scratch);
        for (int ch = 0; ch < 2; ++ch)
            juce::FloatVectorOperations::copy (ring.getWritePointer (ch, slot), scratch.getReadPointer (ch), n);
        ready.store (first + n, std::memory_order_release);
        return true;
    }
    void run() override
    {
        while (! threadShouldExit() && ready.load() < end && floor.load() < end)
            if (! fill()) wait (3);
    }
    static constexpr int pageSize = 4096;
    std::vector<audio::TrackReader> readers;
    std::atomic<Frames> floor, ready;
    Frames end = 0;
    const int capacity;
    juce::AudioBuffer<float> ring, scratch;
};

enum class End { running, stop, device, overflow, disk };
enum class CaptureInput { mixerChannel, deviceInput, partnerRaw };

const PartnerInput* partnerFor (const PartnerInputs& inputs, const juce::Uuid& track)
{
    for (const auto& input : inputs)
        if (input.participantId && input.trackId == track) return &input;
    return nullptr;
}

bool isTarget (const Track& t, juce::uint64 activeInputs)
{
    return t.recArm && (t.partner || t.hasRecordingInput (activeInputs));
}

void holdPeak (std::atomic<float>& cell, const float* input, int frames) noexcept
{
    const auto range = juce::FloatVectorOperations::findMinAndMax (input, frames);
    const float peak = std::max (-range.getStart(), range.getEnd());
    float held = cell.load (std::memory_order_relaxed);
    while (std::isfinite (peak) && peak > held && ! cell.compare_exchange_weak (held, peak, std::memory_order_relaxed)) {}
}

// JUCE packs enabled physical inputs into the callback's pointer array, in device order.
int inputBufferIndex (juce::uint64 active, int first) noexcept
{
    return juce::countNumberOfBits (active & ((juce::uint64 (1) << first) - 1));
}

class Capture final : private juce::Thread
{
public:
    Capture (PeakStore& p, double rateIn, int block, std::function<void (End)> interrupted)
        : Thread ("LiveMix Studio take writer"), peaks (p), rate (rateIn), maxBlock (block),
          fifo (std::max (2 * block + 1, static_cast<int> (rate * recording::queueSeconds) + 1)),
          onInterrupted (std::move (interrupted)) {}
    ~Capture() override
    {
        finish();
        for (auto& t : tracks)
        {
            t->writer.close();
            if (t->writer.createdFile() && t->written.load() == 0) t->clip.file.deleteFile();
        }
    }
    juce::Result open (const Session& s, const juce::File& folder, Frames from, juce::uint64 activeInputs,
                       const std::set<juce::File>& reserved, const PartnerInputs& partners)
    {
        const auto cannotWrite = [&] { return juce::Result::fail (trf ("녹음 폴더에 쓸 수 없습니다. {0}", folder.getFullPathName())); };
        if (folder == juce::File() || folder.createDirectory().failed()) return cannotWrite();
        int lanes = 0;
        for (const auto& t : s.tracks)
            if (isTarget (t, activeInputs))
            {
                auto& dest = *tracks.emplace_back (std::make_unique<Target>());
                dest.trackId = t.id;
                if (t.partner)
                {
                    const auto* input = partnerFor (partners, t.id);
                    if (! input) return juce::Result::fail (tr ("녹음 실패"));
                    dest.input = CaptureInput::partnerRaw;
                    dest.participantId = input->participantId;
                    dest.requestId = input->requestId;
                    dest.plans.resize ((size_t) fifo.getTotalSize());
                    delay = collab::RawPlan::delay (rate);
                }
                else if (t.kind() == TrackKind::deviceInput)
                {
                    dest.input = CaptureInput::deviceInput;
                    dest.deviceBuffer = inputBufferIndex (activeInputs, t.deviceInputFirst);
                }
                else
                    dest.channelId = t.channelId;
                dest.clip.fileChannels = t.stereo ? 2 : 1;
                dest.clip.position = from;
                dest.lane = lanes;
                lanes += dest.clip.fileChannels;
                const auto stem = audio::fileStem (t.name);
                for (juce::uint64 number = 1;; ++number)
                {
                    const auto path = folder.getChildFile (stem + "_" + juce::String (number).paddedLeft ('0', 2) + ".wav");
                    if (reserved.count (path) != 0 || path.exists()) continue;
                    dest.clip.file = path;
                    dest.clip.name = path.getFileNameWithoutExtension();
                    break;
                }
                if (! dest.writer.open (dest.clip.file, rate, dest.clip.fileChannels)) return cannotWrite();
            }
        samples.setSize (lanes, fifo.getTotalSize());
        if (delay) partnerSamples.setSize (2, maxBlock);
        return startThread() ? juce::Result::ok() : juce::Result::fail (tr ("테이크 쓰기 스레드를 시작할 수 없습니다."));
    }
    void end (End reason) noexcept
    {
        if (delay && running()) deadline.store (collab::RawReader::nowMs() + 250);
        auto expected = End::running;
        ending.compare_exchange_strong (expected, reason);
    }
    bool running() const noexcept { return ending.load() == End::running; }
    bool finishing() const noexcept { return asyncStop.load(); }
    bool finishPartnerTake()
    {
        if (! delay || ! running()) return false;
        asyncStop = true;
        end (End::stop);
        notify();
        return true;
    }
    bool recordsChannel (const juce::Uuid& id) const noexcept
    {
        return std::any_of (tracks.begin(), tracks.end(), [&] (const auto& t) {
            return t->input == CaptureInput::mixerChannel && t->channelId == id;
        });
    }

    // The graph lock already covers begin/input/commit. One FIFO reservation covers every armed track.
    void begin (const float* const* inputs, int numInputs, int offset, int n) noexcept
    {
        count1 = count2 = 0;
        if (! running()) return;
        fifo.prepareToWrite (n, index1, count1, index2, count2);
        if (count1 + count2 != n)
        {
            count1 = count2 = 0;
            end (End::overflow);
            return;
        }
        for (auto& t : tracks)
        {
            t->received = false;
            if (t->input == CaptureInput::deviceInput && inputs && t->deviceBuffer + t->clip.fileChannels <= numInputs)
                receive (*t, inputs + t->deviceBuffer, offset);
        }
    }
    void input (const juce::Uuid& channelId, const juce::AudioBuffer<float>& source) noexcept
    {
        if (count1 + count2 == 0) return;
        for (auto& t : tracks)
            if (t->input == CaptureInput::mixerChannel && t->channelId == channelId)
                receive (*t, source.getArrayOfReadPointers(), 0);
    }
    void partnerInput (const juce::Uuid& trackId, const PartnerRawBlock& raw) noexcept
    {
        if (count1 + count2 != raw.frames) return;
        for (auto& t : tracks)
            if (t->input == CaptureInput::partnerRaw && t->trackId == trackId && t->participantId == raw.participantId
                && t->requestId == raw.requestId && t->clip.fileChannels == raw.channels)
            {
                if (raw.plan)
                {
                    t->plans[(size_t) index1] = *raw.plan;
                    t->received = true;
                    return;
                }
                const float* data[] { raw.left, raw.right };
                receive (*t, data, 0);
                t->concealed += raw.concealedFrames;
                t->playoutSilent += raw.silentFrames;
                return;
            }
    }
    void commit() noexcept
    {
        if (count1 + count2 == 0) return;
        for (auto& t : tracks)
        {
            if (t->input == CaptureInput::partnerRaw)
            {
                t->plans[(size_t) index1].span.frames = count1 + count2;
                if (t->received) t->gap = 0;
                else
                {
                    const auto n = static_cast<std::uint64_t> (count1 + count2);
                    t->silent += n;
                    t->gap += n;
                    if (t->gap > t->longest.load()) t->longest = t->gap;
                }
            }
            if (! t->received)
                for (int ch = 0; ch < t->clip.fileChannels; ++ch)
                {
                    samples.clear (t->lane + ch, index1, count1);
                    if (count2) samples.clear (t->lane + ch, index2, count2);
                }
        }
        fifo.finishedWrite (count1 + count2);
        captured += count1 + count2;
        count1 = count2 = 0;
    }
    PartnerTakeQuality quality (const juce::Uuid& id) const
    {
        for (const auto& t : tracks)
            if (t->input == CaptureInput::partnerRaw && t->trackId == id)
                return { static_cast<std::uint64_t> (captured.load()), t->silent.load(), t->longest.load(),
                         t->concealed.load(), t->playoutSilent.load() };
        return {};
    }
    Takes clips (bool final) const
    {
        Takes result;
        for (const auto& t : tracks)
        {
            auto clip = t->clip;
            clip.length = clip.fileLength = final ? t->written.load() : captured.load();
            if (! final || clip.length > 0) result.emplace_back (t->trackId, std::move (clip));
        }
        return result;
    }
    void finish()
    {
        end (End::stop);
        notify();
        waitForThreadToExit (-1);
    }
private:
    struct Target
    {
        CaptureInput input = CaptureInput::mixerChannel;
        juce::Uuid trackId, channelId = juce::Uuid::null();
        int deviceBuffer = -1;
        std::uint32_t participantId = 0;
        std::uint64_t requestId = 0, gap = 0;
        std::atomic<std::uint64_t> silent { 0 }, longest { 0 };
        std::atomic<std::uint64_t> concealed { 0 }, playoutSilent { 0 };
        // One entry at the first FIFO frame of each device block, even when
        // that block wraps. The writer clears ownership before recycling it.
        std::vector<collab::RawPlan> plans;
        collab::RawReader reader;
        std::shared_ptr<collab::RawPackets> epoch;
        uint64_t wireRequest = 0;
        Clip clip;
        int lane = 0;
        bool received = false;
        audio::WaveWriter writer;
        std::atomic<Frames> written { 0 };
    };
    void receive (Target& t, const float* const* inputs, int offset) noexcept
    {
        if (! inputs[0] || (t.clip.fileChannels == 2 && ! inputs[1])) return;
        for (int ch = 0; ch < t.clip.fileChannels; ++ch)
        {
            samples.copyFrom (t.lane + ch, index1, inputs[ch] + offset, count1);
            if (count2) samples.copyFrom (t.lane + ch, index2, inputs[ch] + offset + count1, count2);
        }
        t.received = true;
    }
    bool writeTrack (Target& t, const float* l, const float* r, int count)
    {
        if (! t.writer.write (l, r, count)) return false;
        peaks.appendLive (t.clip.file, t.clip.fileChannels, t.writer.frames() - count, l, r, count);
        t.written.store (t.writer.frames());
        return true;
    }
    bool writeLocal (int start, int count)
    {
        for (auto& t : tracks)
        {
            if (t->input == CaptureInput::partnerRaw) continue;
            const float* l = samples.getReadPointer (t->lane, start);
            const float* r = t->clip.fileChannels == 2 ? samples.getReadPointer (t->lane + 1, start) : nullptr;
            if (! writeTrack (*t, l, r, count)) return false;
        }
        return true;
    }
    bool writePartners (int start, int count, bool hasNext, uint64_t until)
    {
        for (auto& t : tracks)
        {
            if (t->input != CaptureInput::partnerRaw) continue;
            auto& plan = t->plans[(size_t) start];
            auto* l = partnerSamples.getWritePointer (0);
            auto* r = partnerSamples.getWritePointer (1);
            if (plan.packets)
            {
                const bool entering = t->epoch != plan.packets || t->wireRequest != plan.request;
                if (entering)
                {
                    t->epoch = plan.packets;
                    t->wireRequest = plan.request;
                    t->reader.prepare (rate, maxBlock, plan.wire);
                }
                const auto result = t->reader.render (*plan.packets, plan.request, plan.span, l, r, false, until);
                t->concealed += result.concealed;
                t->playoutSilent += result.silent;
                // Fade within the last and first real blocks, leaving the
                // actual length of a device restart or departure unchanged.
                const int fade = std::min (count, (int) std::lround (rate * 0.0025));
                if (entering && t->written.load() > 0)
                    partnerSamples.applyGainRamp (0, fade, 0.0f, 1.0f);
                if (hasNext && t->plans[(start + count) % fifo.getTotalSize()].packets != plan.packets)
                    partnerSamples.applyGainRamp (count - fade, fade, 1.0f, 0.0f);
                plan.packets.reset();
            }
            else
            {
                // An absent route has exact zeroes in the reservation. Offline
                // Studio inputs also supply device-rate PCM directly.
                t->epoch.reset();
                const int first = std::min (count, fifo.getTotalSize() - start);
                for (int ch = 0; ch < t->clip.fileChannels; ++ch)
                {
                    partnerSamples.copyFrom (ch, 0, samples, t->lane + ch, start, first);
                    if (first < count) partnerSamples.copyFrom (ch, first, samples, t->lane + ch, 0, count - first);
                }
            }
            if (! writeTrack (*t, l, t->clip.fileChannels == 2 ? r : nullptr, count)) return false;
        }
        return true;
    }
    void run() override
    {
        Frames sinceHeader = 0;
        int ahead = 0;
        const auto partner = std::find_if (tracks.begin(), tracks.end(), [] (const auto& t) { return ! t->plans.empty(); });
        auto checkpointTime = juce::Time::getMillisecondCounter();
        for (;;)
        {
            // Acquire stop before checking the FIFO: the final committed block belongs to the take.
            const auto reason = ending.load();
            int a, na, b, nb;
            fifo.prepareToRead (ahead + 8192, a, na, b, nb);
            const int added = na + nb - ahead;
            if (added > 0)
            {
                // Keep local disk writes and live peaks at transport time.
                const int start = (a + ahead) % fifo.getTotalSize();
                const int first = std::min (added, fifo.getTotalSize() - start);
                if (! writeLocal (start, first) || (added > first && ! writeLocal (0, added - first)))
                { ending = End::disk; break; }
                ahead += added;
                sinceHeader += added;
            }
            if (! delay)
            {
                if (ahead) fifo.finishedRead (ahead);
                ahead = 0;
            }
            else
            {
                // A take owns its plans across roster/epoch changes. Stop
                // releases D immediately and drains without another callback.
                const auto until = reason == End::running ? 0 : deadline.load();
                int consumed = 0;
                while (ahead > 0)
                {
                    const int slot = (a + consumed) % fifo.getTotalSize();
                    const int count = (*partner)->plans[(size_t) slot].span.frames;
                    const bool pending = std::any_of (tracks.begin(), tracks.end(), [slot] (const auto& t)
                    {
                        return ! t->plans.empty() && t->plans[(size_t) slot].packets;
                    });
                    const int keep = pending && reason == End::running ? delay : 0;
                    if (count > ahead - keep) break;
                    if (! writePartners (slot, count, ahead > count, until)) { ending = End::disk; break; }
                    ahead -= count;
                    consumed += count;
                }
                if (ending.load() == End::disk) break;
                if (consumed) fifo.finishedRead (consumed);
            }
            if (! added && reason != End::running) break;
            const auto now = juce::Time::getMillisecondCounter();
            if (sinceHeader > 0 && (sinceHeader >= static_cast<Frames> (rate) || now - checkpointTime >= recording::checkpointMs))
            {
                for (auto& t : tracks)
                    if (! t->writer.checkpoint()) ending = End::disk;
                if (ending.load() == End::disk) break;
                checkpointTime = now;
                sinceHeader = 0;
            }
            if (! added) wait (3);
        }
        for (auto& t : tracks)
        {
            if (! t->writer.close()) ending = End::disk;
            if (ending.load() == End::disk)
            {
                // Only advertise frames that can actually be reopened after a short write or failed flush.
                auto check = audio::openWave (t->clip.file);
                t->written.store (check ? std::min (check->lengthInSamples, t->written.load()) : 0);
            }
            peaks.finishLive (t->clip.file);
        }
        if (const auto reason = ending.load(); reason != End::stop || asyncStop) onInterrupted (reason);
    }
    PeakStore& peaks;
    const double rate;
    const int maxBlock;
    int delay = 0;
    std::atomic<uint64_t> deadline { 0 };
    std::atomic<bool> asyncStop { false };
    juce::AbstractFifo fifo;
    juce::AudioBuffer<float> samples, partnerSamples;
    std::vector<std::unique_ptr<Target>> tracks;
    std::atomic<End> ending { End::running };
    std::atomic<Frames> captured { 0 };
    int index1 = 0, count1 = 0, index2 = 0, count2 = 0;
    std::function<void (End)> onInterrupted;
};
}

struct StudioEngine::Impl
{
    juce::CriticalSection ownLock;
    juce::CriticalSection* lock = &ownLock;
    PeakStore peaks;
    Session session;
    std::shared_ptr<int> lifetime = std::make_shared<int> (0);
    std::unique_ptr<Playback> player;
    std::unique_ptr<Capture> capture;
    std::atomic<int> source { -1 };
    std::atomic<juce::uint64> activeInputs { 0 }, meteredInputs { 0 };
    std::array<std::atomic<float>, MixSession::maxDeviceChannels> inputPeaks {};
    PartnerDirectory* directory = nullptr; // message thread only
    PartnerInputs partners {};
    std::array<std::array<std::atomic<float>, 2>, maxConnectedPartners> partnerPeaks {};
    std::vector<std::pair<juce::Uuid, PartnerTakeQuality>> lastQuality;
    int chunkFrames = 0;

    RecordingBlock checkInputs (double deviceRate, juce::uint64 active, bool preview = false) const
    {
        if (capture && ! (preview && capture->finishing())) return RecordingBlock::recording;
        if (deviceRate <= 0) return RecordingBlock::deviceStopped;
        if ((session.rateEstablished || session.length() > 0) && session.sampleRate != deviceRate)
            return RecordingBlock::rateMismatch;
        // Pending requests are deliberately not armed tracks yet. Never silently omit one.
        for (const auto& input : partners)
        {
            if (! input.participantId) continue;
            const auto* t = session.findTrack (input.trackId);
            if (! directory || ! t || ! t->partner || ! t->recArm || ! input.requestId || ! input.streamEpoch
                || input.channels != (t->stereo ? 2 : 1) || t->stereo == t->partner->web)
                return RecordingBlock::partnerNotReady;
            const auto current = directory->state (input.participantId, input.requestId);
            if (current.status != PartnerStatus::receiving || current.streamEpoch != input.streamEpoch)
                return RecordingBlock::partnerNotReady;
        }
        int count = 0;
        for (const auto& t : session.tracks)
            if (isTarget (t, active))
            {
                if (t.partner && ! partnerFor (partners, t.id)) return RecordingBlock::partnerNotReady;
                ++count;
            }
        if (count > Session::maxRecordingTracks) return RecordingBlock::tooManyTracks;
        return count == 0 ? RecordingBlock::noInput : RecordingBlock::none;
    }
    double rate = 0, ratio = 1, recordedRate = 0;
    int block = 0;
    unsigned generation = 0;
    Frames from = 0, elapsed = 0;
    std::atomic<bool> playing { false };
    std::atomic<Frames> cursor { 0 };
    Frames position() const noexcept { return from + static_cast<Frames> (static_cast<double> (elapsed) * ratio); }
};

StudioEngine::StudioEngine() : impl (std::make_unique<Impl>()) {}
StudioEngine::~StudioEngine()
{
    stop();
    impl->lifetime.reset();
}
PeakStore& StudioEngine::getPeaks() noexcept { return impl->peaks; }
void StudioEngine::useGraphLock (juce::CriticalSection& lock) { impl->lock = &lock; }
void StudioEngine::prepare (double rate, int block, const juce::BigInteger& activeInputs)
{
    const auto mask = activeInputs.getBitRangeAsInt (0, 32) | (juce::uint64 (activeInputs.getBitRangeAsInt (32, 32)) << 32);
    bool notifyController;
    {
        const juce::ScopedLock guard (*impl->lock);
        if (impl->capture) impl->capture->end (End::device);
        notifyController = (impl->playing && ! impl->capture) || (rate > 0 && rate != impl->rate) || mask != activeDeviceInputs();
        impl->activeInputs.store (mask, std::memory_order_relaxed);
        for (auto& peak : impl->inputPeaks) peak.store (0.0f, std::memory_order_relaxed);
        for (auto& pair : impl->partnerPeaks)
            for (auto& cell : pair) cell.store (0.0f, std::memory_order_relaxed);
        impl->playing = false;   // keep the last rendered cursor until the controller handles the stop
        impl->rate = rate;
        impl->block = block;
    }
    if (notifyController)
    {
        auto* messages = juce::MessageManager::getInstanceWithoutCreating();
        if (messages && messages->isThisTheMessageThread()) deviceChanges.sendSynchronousChangeMessage();
        else deviceChanges.sendChangeMessage();
    }
}
void StudioEngine::deviceStopped() { prepare (0, 0, {}); }
void StudioEngine::stopIfRecordingChannel (const juce::Uuid& id)
{
    if (! isRecording() || ! impl->capture->recordsChannel (id)) return;
    // The writer and its FIFO have a fixed layout for the whole take. Drain the last complete
    // block and let the controller place it before the mixer changes the source.
    {
        const juce::ScopedLock guard (*impl->lock);
        impl->capture->end (End::stop);
        impl->playing = false;
    }
    if (onTakeInterrupted) onTakeInterrupted ({});
}
juce::uint64 StudioEngine::activeDeviceInputs() const noexcept { return impl->activeInputs.load (std::memory_order_relaxed); }
float StudioEngine::readDeviceInputLevel (int first) noexcept
{
    return impl->inputPeaks[static_cast<size_t> (first)].exchange (0.0f, std::memory_order_relaxed);
}
void StudioEngine::setPartnerInputs (PartnerDirectory* directory, const PartnerInputs& inputs)
{
    impl->directory = directory;
    if (impl->partners == inputs) return;
    for (auto& t : impl->session.tracks)
        if (t.partner)
        {
            const auto* input = partnerFor (inputs, t.id);
            t.recArm = input && input->streamEpoch != 0;
        }
    // The callback already holds the graph lock. Publish just the two routes, leaving
    // the playback readers and the take's original targets in place.
    const juce::ScopedLock guard (*impl->lock);
    for (size_t i = 0; i < inputs.size(); ++i)
        if (! (impl->partners[i] == inputs[i]))
            for (auto& cell : impl->partnerPeaks[i]) cell.store (0.0f, std::memory_order_relaxed);
    impl->partners = inputs;
}
float StudioEngine::readPartnerLevel (const juce::Uuid& id, int side) noexcept
{
    for (size_t i = 0; i < impl->partners.size(); ++i)
    {
        const auto& p = impl->partners[i];
        if (p.trackId == id && juce::isPositiveAndBelow (side, p.channels))
            return impl->partnerPeaks[i][static_cast<size_t> (side)].exchange (0.0f, std::memory_order_relaxed);
    }
    return 0;
}
double StudioEngine::takeRate() const noexcept { return impl->recordedRate; }
double StudioEngine::deviceRate() const
{
    const juce::ScopedLock guard (*impl->lock);
    return impl->rate;
}

void StudioEngine::setSession (const Session& s)
{
    impl->session = s;
    juce::uint64 metered = 0;
    for (const auto& t : s.tracks) metered |= t.deviceInputMask();
    impl->meteredInputs.store (metered, std::memory_order_relaxed);
    Frames position;
    int block;
    double ratio;
    Takes takes;
    {
        const juce::ScopedLock guard (*impl->lock);
        if (! impl->playing) return;
        position = impl->position();
        block = impl->block;
        ratio = impl->ratio;
        if (impl->capture) takes = impl->capture->clips (false);
    }
    auto next = std::make_unique<Playback> (s, takes, position, ratio, block);
    const juce::ScopedLock guard (*impl->lock);
    impl->player.swap (next);
}

bool StudioEngine::play (Frames from)
{
    if (impl->capture) return false;
    double rate;
    int block;
    {
        const juce::ScopedLock guard (*impl->lock);
        rate = impl->rate; block = impl->block;
    }
    if (rate <= 0) return false;
    from = std::max<Frames> (0, from);
    const double ratio = impl->session.sampleRate / rate;
    auto next = std::make_unique<Playback> (impl->session, Takes(), from, ratio, block);
    const juce::ScopedLock guard (*impl->lock);
    if (impl->rate != rate || impl->block != block) return false;
    impl->player.swap (next);
    impl->from = from; impl->elapsed = 0; impl->ratio = ratio;
    impl->cursor = from;
    ++impl->generation;
    impl->playing = true;
    return true;
}

RecordingBlock StudioEngine::recordingBlock() const
{
    return impl->checkInputs (deviceRate(), activeDeviceInputs(), true);
}

juce::String StudioEngine::record (Frames from, const juce::File& folder, std::set<juce::File> historyFiles,
                                   RecordingBlock* blocked)
{
    double rate;
    int block;
    juce::uint64 activeInputs;
    {
        const juce::ScopedLock guard (*impl->lock);
        rate = impl->rate; block = impl->block;
        activeInputs = activeDeviceInputs();
    }
    const auto& s = impl->session;
    const auto refusal = impl->checkInputs (rate, activeInputs);
    if (blocked) *blocked = refusal;
    if (refusal == RecordingBlock::recording) return tr ("이전 테이크를 먼저 정지해 주세요.");
    if (refusal == RecordingBlock::deviceStopped) return tr ("오디오 장치가 멈춰 있습니다.");
    if (refusal == RecordingBlock::rateMismatch)
        return trf ("장치 레이트({0} Hz)가 세션 레이트({1} Hz)와 다릅니다.", juce::String (rate), juce::String (s.sampleRate));
    if (refusal == RecordingBlock::noInput) return tr ("녹음 대기 중인 마이크 트랙이 없습니다.");
    if (refusal == RecordingBlock::partnerNotReady) return tr ("합방 상대의 원음이 아직 연결되지 않았습니다.");
    if (refusal != RecordingBlock::none) return tr ("녹음 실패");
    const auto serial = impl->generation + 1;
    auto next = std::make_unique<Capture> (impl->peaks, rate, block,
        [this, weak = std::weak_ptr<int> (impl->lifetime), serial] (End end)
        {
            juce::MessageManager::callAsync ([this, weak, serial, end]
            {
                if (weak.expired() || serial != impl->generation || ! onTakeInterrupted) return;
                if (end == End::stop)
                {
                    if (impl->capture) onTakeInterrupted ({});
                    return;
                }
                const auto reason = end == End::device ? tr ("오디오 장치가 멈춰 테이크를 종료했습니다.")
                    : end == End::overflow ? tr ("디스크 쓰기가 입력을 따라가지 못해 테이크를 종료했습니다.")
                    : tr ("오디오 파일 쓰기에 실패해 테이크를 종료했습니다.");
                onTakeInterrupted (reason);
            });
        });
    from = std::max<Frames> (0, from);
    audio::collectFiles (s, historyFiles);
    if (const auto result = next->open (s, folder, from, activeInputs, historyFiles, impl->partners); result.failed())
    {
        if (blocked) *blocked = RecordingBlock::openFailed;
        return result.getErrorMessage();
    }
    auto player = std::make_unique<Playback> (s, next->clips (false), from, 1.0, block);
    // Check again after the disk opens and playback priming, outside the graph lock.
    // An unpublished Capture owns and removes all of its empty files on refusal.
    if (const auto check = impl->checkInputs (rate, activeInputs); check != RecordingBlock::none)
    {
        if (blocked) *blocked = check;
        return tr ("녹음 실패");
    }
    const juce::ScopedLock guard (*impl->lock);
    if (impl->rate != rate || impl->block != block || activeInputs != activeDeviceInputs())
    {
        if (blocked) *blocked = RecordingBlock::deviceChanged;
        return tr ("녹음 준비 중 오디오 장치가 바뀌었습니다.");
    }
    impl->generation = serial;
    impl->capture = std::move (next);
    impl->player.swap (player);
    impl->recordedRate = rate;
    impl->from = from; impl->elapsed = 0; impl->ratio = 1;
    impl->cursor = from;
    impl->playing = true;
    return {};
}

bool StudioEngine::finishPartnerTake()
{
    const juce::ScopedLock guard (*impl->lock);
    if (! impl->capture || ! impl->capture->finishPartnerTake()) return false;
    impl->playing = false;
    return true;
}

Takes StudioEngine::stop()
{
    std::unique_ptr<Capture> capture;
    std::unique_ptr<Playback> player;
    {
        const juce::ScopedLock guard (*impl->lock);
        impl->playing = false; impl->elapsed = 0;
        impl->cursor = impl->from;
        capture.swap (impl->capture);
        player.swap (impl->player);
        if (capture) capture->end (End::stop);
    }
    if (! capture) return {};
    capture->finish();
    auto takes = capture->clips (true);
    if (! takes.empty())
    {
        impl->lastQuality.clear();
        for (const auto& take : takes)
            if (const auto q = capture->quality (take.first); q.frames != 0)
                impl->lastQuality.emplace_back (take.first, q);
        impl->session.sampleRate = impl->recordedRate;
        impl->session.rateEstablished = true;
    }
    return takes;
}
PartnerTakeQuality StudioEngine::getTakeQuality (const juce::Uuid& id) const
{
    if (impl->capture) return impl->capture->quality (id);
    for (const auto& item : impl->lastQuality)
        if (item.first == id) return item.second;
    return {};
}
void StudioEngine::clearTakeQuality() { impl->lastQuality.clear(); }
bool StudioEngine::isPlaying() const noexcept
{
    return impl->playing && (! impl->capture || impl->capture->running());
}
bool StudioEngine::isRecording() const noexcept
{
    return impl->capture && impl->capture->running();
}
Frames StudioEngine::getPosition() const noexcept
{
    return impl->cursor.load();
}
Takes StudioEngine::takesInProgress() const
{
    return impl->capture ? impl->capture->clips (false) : Takes();
}
void StudioEngine::setCollabSource (std::optional<CollabSource> s)
{
    impl->source.store (s ? static_cast<int> (*s) : -1, std::memory_order_relaxed);
}
std::optional<StudioEngine::CollabSource> StudioEngine::collabSource() const noexcept
{
    const auto s = impl->source.load (std::memory_order_relaxed);
    return s < 0 ? std::nullopt : std::optional (static_cast<CollabSource> (s));
}
void StudioEngine::beginChunk (const float* const* inputs, int numInputs, int offset, int n) noexcept
{
    impl->chunkFrames = n;
    if (impl->capture) impl->capture->begin (inputs, numInputs, offset, n);
    if (! inputs || ! collabSource()) return;   // meters run while the studio window is open
    const auto active = activeDeviceInputs();
    auto metered = impl->meteredInputs.load (std::memory_order_relaxed) & active;
    for (int first = 0; metered != 0; ++first, metered >>= 1)
    {
        if ((metered & 1) == 0) continue;
        const int index = inputBufferIndex (active, first);
        if (index >= numInputs || ! inputs[index]) continue;
        holdPeak (impl->inputPeaks[static_cast<size_t> (first)], inputs[index] + offset, n);
    }
}
void StudioEngine::captureRaw (const juce::Uuid& channelId, const juce::AudioBuffer<float>& input) noexcept
{
    if (impl->capture) impl->capture->input (channelId, input);
}
bool StudioEngine::renderPlaybackChunk (juce::AudioBuffer<float>& output, int n) noexcept
{
    if (! isPlaying()) return false;
    return impl->player && impl->player->render (output, impl->from, impl->elapsed, impl->ratio, n);
}
void StudioEngine::capturePartnerRaw (const PartnerRawBlocks& blocks) noexcept
{
    if (impl->chunkFrames <= 0) return;
    for (size_t i = 0; i < impl->partners.size(); ++i)
    {
        const auto& input = impl->partners[i];
        if (! input.streamEpoch || ! input.requestId) continue;
        for (const auto& raw : blocks)
        {
            if (! raw.available || raw.participantId != input.participantId || raw.requestId != input.requestId
                || raw.streamEpoch != input.streamEpoch || raw.frames != impl->chunkFrames || raw.channels != input.channels
                || (! raw.plan && (! raw.left || (raw.channels == 2 && ! raw.right)))) continue;
            if (impl->capture) impl->capture->partnerInput (input.trackId, raw);
            if (raw.plan)
            {
                for (int ch = 0; ch < raw.channels; ++ch)
                    holdPeak (impl->partnerPeaks[i][ch], &raw.plan->levels[ch], 1);
                break;
            }
            holdPeak (impl->partnerPeaks[i][0], raw.left, raw.frames);
            if (raw.channels == 2) holdPeak (impl->partnerPeaks[i][1], raw.right, raw.frames);
            break;
        }
    }
}
void StudioEngine::commitChunk (int n) noexcept
{
    impl->chunkFrames = 0;
    if (! impl->playing) return;
    if (impl->capture)
    {
        impl->capture->commit();
        if (! impl->capture->running()) return;
    }
    impl->elapsed += n;
    impl->cursor.store (impl->position(), std::memory_order_relaxed);
}
bool StudioEngine::finishChunk (juce::AudioBuffer<float>& output, int n) noexcept
{
    const bool audio = renderPlaybackChunk (output, n);
    commitChunk (n);
    return audio;
}
}
