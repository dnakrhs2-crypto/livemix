#include "CollabRawPlayout.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace gocue::livemix::collab
{
namespace c = contracts;

// Retain more than the Studio FIFO's four seconds. The transport is the only
// producer. Two readers can borrow a published slot at once. No audio-thread
// wait, allocation, or destruction on roster changes.
struct RawPackets
{
    using Packet = std::array<float, framesPerPacket * channels>;
    struct Slot
    {
        static constexpr unsigned writing = 1u << 31;
        mutable std::atomic<unsigned> users { 0 };
        std::atomic<uint64_t> frame { UINT64_MAX };
        uint64_t request = 0;
        Packet pcm {};
        std::array<float, 2> levels {};

        bool read (uint64_t at, uint64_t id, Packet* out, std::array<float, 2>* meter = nullptr) const noexcept
        {
            // A meter looking for a not-yet-arrived packet must not reserve
            // its empty slot against the producer.
            if (frame.load (std::memory_order_acquire) != at) return false;
            const auto state = users.fetch_add (1, std::memory_order_acquire);
            const bool valid = ! (state & writing) && request == id && frame == at;
            if (valid && out) *out = pcm;
            if (valid && meter)
                for (int i = 0; i < channels; ++i) (*meter)[i] = std::max ((*meter)[i], levels[i]);
            users.fetch_sub (1, std::memory_order_release);
            return valid;
        }
    };
    std::array<Slot, 2048> slots;
    Slot& at (uint64_t frame) noexcept { return slots[(frame / framesPerPacket) % slots.size()]; }
    const Slot& at (uint64_t frame) const noexcept { return slots[(frame / framesPerPacket) % slots.size()]; }
    mutable std::atomic<uint64_t> cursor { 0 };
    std::atomic<uint64_t> latest { 0 };

    // A paused device can resume numbering exactly where it stopped. Close
    // the old segment at that point, so pending audio in either reader cannot
    // consume the resumed PCM twice. Only backwards jumps > 300 ms split it.
    std::array<std::atomic<uint64_t>, 32> ends {};
    uint64_t end (unsigned segment) const noexcept
    {
        const auto e = ends[segment % ends.size()].load();
        return e ? e - 1 : UINT64_MAX;
    }
    bool fetch (uint64_t frame, uint64_t request, Packet& dst, uint64_t deadline) const noexcept
    {
        const auto& slot = at (frame);
        while (! slot.read (frame, request, &dst))
        {
            // Only the writer passes a deadline. A single stop budget covers
            // all tracks and their FIR history, with no device callbacks.
            if (! deadline || RawReader::nowMs() >= deadline) return false;
            std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }
        return true;
    }
};

CollabRawPlayout::CollabRawPlayout (uint32_t source, uint32_t stream, bool mono, uint64_t studioHandle,
                                    const CollabRawPlayout* previous)
    : origin (source), epoch (stream), web (mono), handle (studioHandle),
      totals (previous ? previous->totals : std::make_shared<Totals>()),
      epochChanges (previous ? previous->epochChanges + 1 : 0)
{
    if (web) approved.store (handle);
}

void CollabRawPlayout::prepare (double deviceRate, int maxBlock, uint32_t wire)
{
    rate = deviceRate;
    ratio = wire / rate;
    plan = {};
    plan.packets = std::make_shared<RawPackets>();
    plan.wire = wire;
    reader.prepare (rate, maxBlock, wire);
    segment = 0;
    spans.resize ((size_t) RawPlan::delay (rate) + 2); // even one-frame callbacks
    ready.store (0); peak.store (0);
}

void CollabRawPlayout::approve (uint64_t requestId) noexcept
{
    if (! web && approved.load() != requestId) approved.store (requestId);
}

bool CollabRawPlayout::push (const c::HeaderV2& h, const uint8_t* pcm, uint64_t request) noexcept
{
    if (! plan.packets || ! pcm || ! request || request != approved.load() || h.origin != origin || h.streamEpoch != epoch
        || ! validHeaderV2 (h) || (web ? h.kind != c::Kind::audio || h.flags != c::Flags::monoPcm16
                                      : h.kind != c::Kind::rawAudio || h.flags != c::Flags::stereoPcm24)) return false;
    auto& packets = *plan.packets;
    if (h.firstFrame < packets.cursor.load()) { ++totals->late; return false; }
    auto& slot = packets.at (h.firstFrame);
    RawPackets::Packet input;
    if (web)
    {
        std::array<float, framesPerPacket> mono;
        unpackPcm16 (pcm, mono.data(), framesPerPacket);
        for (size_t i = 0; i < mono.size(); ++i) input[2 * i] = input[2 * i + 1] = mono[i];
    }
    else unpackPcm24 (pcm, input.data(), framesPerPacket);
    std::array<float, 2> levels {};
    for (size_t i = 0; i < input.size(); ++i) levels[i % 2] = std::max (levels[i % 2], std::abs (input[i]));
    unsigned empty = 0;
    if (! slot.users.compare_exchange_strong (empty, RawPackets::Slot::writing, std::memory_order_acquire)) return false;
    const bool publish = slot.request != request || slot.frame < h.firstFrame;
    if (publish)
    {
        slot.request = request;
        slot.pcm = input; slot.levels = levels;
        slot.frame.store (h.firstFrame, std::memory_order_release);
    }
    slot.users.fetch_sub (RawPackets::Slot::writing, std::memory_order_release);
    if (publish)
    {
        packets.latest.store (std::max (packets.latest.load(), h.firstFrame + framesPerPacket));
        const auto level = std::max (levels[0], levels[1]);
        float held = peak.load();
        while (held < level && ! peak.compare_exchange_weak (held, level)) {}
    }
    return publish;
}

uint64_t RawReader::nowMs() noexcept
{
    return (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds> (
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void RawReader::prepare (double rate, int block, uint32_t wire)
{
    storage.resize ((lm_asrc_size (channels) + sizeof (double) - 1) / sizeof (double));
    asrc = reinterpret_cast<lm_asrc*> (storage.data());
    lm_asrc_init (asrc, channels, wire, rate);
    plc.prepare (rate);
    output.resize ((size_t) block * channels);
    fadeFrames = std::max (1, (int) std::lround (0.005 * rate));
    reset();
}

void RawReader::prime (const RawPackets& packets, uint64_t request, double first, uint64_t deadline) noexcept
{
    const auto whole = (uint64_t) first;
    next = whole - whole % framesPerPacket;
    position = framesPerPacket;
    // Restore FIR history for a take starting mid-packet. This is exclusively
    // the pre-chain PCM of this request, even if the monitor used PLC.
    constexpr int taps = 32;
    std::array<float, taps * channels> prior {};
    int remaining = (int) std::min<uint64_t> (taps, whole);
    for (uint64_t end = whole; remaining > 0;)
    {
        const auto start = (end - 1) / framesPerPacket * framesPerPacket;
        const int n = std::min (remaining, (int) (end - start));
        if (packets.fetch (start, request, packet, deadline))
            std::copy_n (packet.data() + (end - start - n) * channels, n * channels,
                         prior.data() + (taps - remaining) * channels);
        end -= n;
        remaining -= n;
    }
    lm_asrc_prime (asrc, first - whole, prior.data(), taps);
    plc.reset();
    gap = 0; history = false; initialized = true;
}

RawReader::Result RawReader::render (const RawPackets& packets, uint64_t request, const RawSpan& span,
                                     float* left, float* right, bool publishCursor, uint64_t deadline) noexcept
{
    Result result;
    int skip = 0;
    if (! initialized || span.realign)
    {
        prime (packets, request, span.first, deadline);
        skip = (int) ((uint64_t) span.first % framesPerPacket);
        fade = span.realign ? 2 * fadeFrames : 0;
    }
    lm_asrc_set_correction_ppm (asrc, span.ppm);
    for (int made = 0; made < span.frames;)
    {
        if (position == framesPerPacket)
        {
            const auto end = packets.end (span.segment);
            if (publishCursor) packets.cursor.store (std::min (next + framesPerPacket, end));
            real = next < end && packets.fetch (next, request, packet, deadline);
            if (! real) { ++result.missingPackets; packet.fill (0); }
            next += framesPerPacket;
            position = skip; skip = 0;
        }
        int used = 0;
        auto* dst = output.data() + (size_t) made * channels;
        const int n = lm_asrc_process (asrc, packet.data() + position * channels,
                                       framesPerPacket - position, &used, dst, span.frames - made);
        position += used;
        if (n == 0) continue;
        if (real)
        {
            plc.receive (dst, n);
            history = true;
            gap = 0;
        }
        else
        {
            const int covered = history ? plc.conceal (dst, n) : 0;
            if (! history) std::fill_n (dst, n * channels, 0.0f);
            result.concealed += covered;
            result.silent += n - covered;
            gap += n;
            result.longest = std::max (result.longest, gap);
        }
        for (int i = 0; i < n; ++i)
        {
            if (fade > 0)
            {
                --fade;
                for (int ch = 0; ch < channels; ++ch)
                    dst[i * 2 + ch] = fade >= fadeFrames ? tail[ch] * ((float) (fade - fadeFrames) / fadeFrames)
                                                         : dst[i * 2 + ch] * (1.0f - (float) fade / fadeFrames);
                if (real && fade >= fadeFrames) ++result.silent;
            }
            left[made + i] = dst[i * 2]; right[made + i] = dst[i * 2 + 1];
        }
        made += n;
    }
    if (fade < fadeFrames) tail = { left[span.frames - 1], right[span.frames - 1] };
    return result;
}

c::PartnerRawBlock CollabRawPlayout::pull (CollabPlayout::Clock clock, float* left, float* right, int n) noexcept
{
    const auto request = approved.load();
    if (plan.request != request)
    {
        plan.request = request;
        head = tail = 0;
        goodFrames = goodBlocks = buffered = unclocked = 0;
        started = false;
        reader.reset();
        plan.packets->cursor.store (0);
    }
    plan.span = {};
    plan.levels = {};
    if (! request || n <= 0) return {};
    c::PartnerRawBlock block { origin, handle, epoch, web ? 1 : 2, n, left, web ? left : right };
    std::fill_n (left, n, 0.0f);
    std::fill_n (right, n, 0.0f);

    // Advance the sender clock at device time, then delay its decisions by
    // exactly D device frames. Thus even a stop before D has an exact start.
    // During a refill coast on the last clock estimate. Never inherit seeks.
    if (! started)
    {
        if (! clock.playing) return block;
        first = clock.frame;
    }
    const double error = clock.playing ? (clock.frame - first) / plan.wire : 0.0;
    const bool realign = clock.playing && (std::abs (error) > 0.300 || unclocked > RawPlan::delay (rate));
    if (error < -0.300)
    {
        const auto resume = (uint64_t) clock.frame / framesPerPacket * framesPerPacket;
        auto& packets = *plan.packets;
        packets.ends[segment % packets.ends.size()].store (resume + 1);
        packets.ends[++segment % packets.ends.size()].store (0);
        if (packets.cursor.load() > resume) packets.cursor.store (resume);
    }
    unclocked = clock.playing ? 0 : std::min (unclocked + n, RawPlan::delay (rate) + 1);
    if (realign) first = clock.frame;
    const double adjust = realign ? 0.0 : std::clamp (error * 1.0e6 / 30.0, -300.0, 300.0);
    errorMs.store (error * 1000.0);
    tracking.store (adjust);
    const double ppm = clock.ppm + adjust;
    const double step = ratio * (1.0 + ppm * 1.0e-6);
    const auto last = (uint64_t) (first + (n - 1) * step);
    bool complete = true;
    for (auto f = (uint64_t) first / framesPerPacket * framesPerPacket; f <= last; f += framesPerPacket)
        complete &= plan.packets->at (f).read (f, request, nullptr, &plan.levels);
    if (! started && ! complete) return block;
    started = true;
    if (ready.load() != request)
    {
        if (! complete || ! clock.playing) goodFrames = goodBlocks = 0;
        else
        {
            goodFrames += n;
            if (++goodBlocks >= 2 && goodFrames >= (int) std::ceil (rate * 0.020)) ready.store (request);
        }
    }
    plan.span = { first, ppm, n, realign, segment };
    first += n * step;
    spans[tail] = plan.span;
    tail = (tail + 1) % spans.size();
    buffered += n;
    const int due = std::max (0, buffered - RawPlan::delay (rate));
    int offset = n - due;
    while (offset < n)
    {
        auto& current = spans[head];
        auto part = current;
        part.frames = std::min (current.frames, n - offset);
        // Once even D has elapsed with the device clock stopped, keep the
        // receiver open at the last actual packet until its clock resumes.
        const bool stalled = unclocked >= RawPlan::delay (rate);
        if (stalled) plan.packets->cursor.store (std::min (plan.packets->cursor.load(), plan.packets->latest.load()));
        const auto q = reader.render (*plan.packets, request, part, left + offset, right + offset, ! stalled);
        current.realign = false;
        current.frames -= part.frames;
        if (! current.frames) head = (head + 1) % spans.size();
        offset += part.frames;
        buffered -= part.frames;
        block.concealedFrames += q.concealed;
        block.silentFrames += q.silent;
        totals->missingPackets += q.missingPackets;
        const auto ms = 1000.0 * q.longest / rate;
        if (ms > totals->longestMs.load()) totals->longestMs.store (ms);
    }
    block.available = due != 0;
    for (int i = n - due; i < n; ++i) block.peak = std::max ({ block.peak, std::abs (left[i]), std::abs (right[i]) });
    totals->real += due - block.concealedFrames - block.silentFrames;
    totals->concealed += block.concealedFrames;
    totals->silence += block.silentFrames;
    return block;
}

RawPlaybackStats CollabRawPlayout::stats() const noexcept
{
    RawPlaybackStats s;
    const auto request = approved.load();
    if (request && ready.load() == request) s.playback = RawPlayback::receiving;
    else if (epochChanges) s.playback = RawPlayback::recovering;
    else if (request) s.playback = RawPlayback::buffering;
    s.realFrames = totals->real.load(); s.concealedFrames = totals->concealed.load(); s.silentFrames = totals->silence.load();
    s.missingFrames = s.concealedFrames + s.silentFrames;
    s.missingPackets = totals->missingPackets.load(); s.latePackets = totals->late.load();
    s.longestGapMs = totals->longestMs.load(); s.epochChanges = epochChanges;
    s.alignmentMs = errorMs.load(); s.trackingPpm = tracking.load();
    if (plan.packets) s.cursor = plan.packets->cursor.load();
    const auto count = s.realFrames + s.missingFrames;
    if (count) s.lossPercent = 100.0 * s.missingFrames / count;
    return s;
}
}
