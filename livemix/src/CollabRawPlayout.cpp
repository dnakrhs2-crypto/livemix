#include "CollabRawPlayout.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace gocue::livemix::collab
{
namespace c = contracts;

// Each reservation keeps its original segment until its source coordinate
// reaches stop + shift. Both readers may meet the decision first (the writer
// on stop). A negative shift is provisional, a positive one is immutable.
// An undecided candidate has no steady arrival line yet.
struct PauseBoundary
{
    static constexpr int64_t waiting = -2, undecided = -1;
    std::atomic<uint64_t> stop { 0 };
    // Exclusive end of the packet already rendered as a gap by the device.
    // The network cursor stays at stop, since these numbers can still be
    // the beginning of the resumed stream. Only the device advances this.
    mutable std::atomic<uint64_t> gapEnd { 0 };
    mutable std::atomic<int64_t> shift { 0 };

    void reset() noexcept { gapEnd.store (0); shift.store (0); }
    bool passed() const noexcept { return gapEnd.load() != 0; }
    bool canResumeOriginal (uint64_t high, double reading = 0) const noexcept
    {
        // high is exclusive as well. Mere progress through the backlog
        // cannot release stop while the next original packet is still ahead.
        return high > gapEnd.load() && high > reading;
    }
    bool missed (uint64_t packet) const noexcept
    {
        // A disk reader running behind the device must not fill this gap
        // retrospectively when a drained queue returns to the old timeline.
        return packet < gapEnd.load() && packet >= stop.load();
    }

    int64_t resolve (double last, const std::atomic<uint64_t>& latest,
                     uint32_t wire, uint64_t deadline) const noexcept
    {
        auto value = shift.load();
        if (value >= 0) return value;
        const auto high = latest.load();
        const auto began = deadline ? RawReader::nowMs() : 0;
        while (value < 0)
        {
            const auto at = stop.load();
            // If D already passed the stop, even a lagging disk reader must
            // leave that gap alone. Only the restart can change its output.
            if (last < at) break;
            if (value != waiting && passed() && last < at - (double) value) break;
            if (deadline && RawReader::nowMs() < deadline)
            {
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
                value = shift.load();
                continue;
            }
            if (value == waiting)
            {
                // A stopped device may receive its first late packets during
                // the final wait without another callback to observe them.
                if (deadline && (passed() ? canResumeOriginal (latest.load(), last) : latest.load() > at)) return 0;
                break;
            }
            // At transport stop the receiver may outlive the last device
            // callback. Count any additional catch-up during the writer wait.
            const bool caughtUp = deadline && latest.load() > high + (RawReader::nowMs() - began + 25) * wire / 1000;
            const bool original = passed() ? canResumeOriginal (latest.load(), last) : value == undecided || caughtUp;
            const auto decided = original ? 0 : -value;
            if (shift.compare_exchange_strong (value, decided)) return decided;
        }
        return value;
    }
};

// The device callback timestamps the leading edge of the raw stream. In a
// two-second window keep the packet furthest ahead of nominal time, so a
// late burst, reordering or a retransmission cannot slow down the estimate.
// All times are device seconds. Only the audio thread mutates this state.
struct ArrivalClock
{
    struct Point { double time = -1, lead = 0; };
    std::array<Point, 8> history {};
    Point best;
    size_t windows = 0;
    double now = 0, ppm = 0, lastTime = 0;
    uint64_t latest = 0;
    double candidateTime = 0, initial = 0, shift = 0, before = 0;
    double checkpoint = 0, priorShift = 0;
    int gains = 0;

    // Start at the end of the first batch. Keep two successive 50 ms
    // observations so a run of normal arrivals can retire an earlier burst.
    struct Arrival { double time = 0; uint64_t end = 0; };
    Arrival base, recent;

    bool holdRestart (bool first, uint64_t high, double speed, uint64_t gapEnd, double untilRestart) noexcept
    {
        constexpr double window = 0.050;
        if (first) base = recent = { now, high };
        if (now - recent.time >= window)
        {
            base = recent;
            recent = { now, high };
        }
        const double elapsed = now - base.time;
        const double normal = elapsed * speed;
        const double gain = (high - base.end) - normal;
        if (gain <= 0.025 * speed) return false; // ordinary arrival jitter
        // Do not shorten the restart during a fast initial drain while
        // collecting the first full interval for the rate estimate.
        if (elapsed < window) return true;

        // Project the cumulative excess rate against the moving reader.
        // The next complete packet must arrive before the held restart.
        const auto needed = gapEnd + framesPerPacket - high;
        return needed * normal < untilRestart * gain;
    }

    void estimate (uint32_t wire, bool advanced) noexcept
    {
        if (now >= 2.0 * (windows + 1))
        {
            const auto& old = history[windows % history.size()];
            if (old.time >= 0 && best.time > old.time)
            {
                const double slope = (best.lead - old.lead) * 1.e6 / (best.time - old.time);
                // A step in path delay is not a change in oscillator speed.
                if (std::abs (slope) <= 1200) ppm += (std::clamp (slope, -1000.0, 1000.0) - ppm) * 0.25;
            }
            history[windows++ % history.size()] = best;
            best = {};
        }
        const double lead = (double) latest / wire - now;
        if (advanced && (best.time < 0 || lead > best.lead)) best = { now, lead };
    }

    // A hole in packet numbers advances the source clock. A pause instead
    // leaves a persistent step in the arrival line. Let a burst catch up
    // before deciding, keeping the old end open to late packets meanwhile.
    void observe (uint64_t high, uint32_t wire, bool started, double unread, PauseBoundary& boundary) noexcept
    {
        auto pending = boundary.shift.load();
        if (pending == 0 && started && latest && now - lastTime > 0.300)
        {
            // Protect the stopped number before the transport can publish
            // its reuse. This is a read limit only, not a segment change.
            boundary.stop.store (latest);
            boundary.gapEnd.store (0);
            pending = PauseBoundary::waiting;
            boundary.shift.store (pending);
        }
        if (high <= latest) return;
        const double speed = wire * (1 + ppm * 1.e-6);
        if (pending < 0)
        {
            const auto at = boundary.stop.load();
            const double lag = (now - before) * speed - (high - at);
            const bool first = pending == PauseBoundary::waiting;
            if (first)
            {
                candidateTime = checkpoint = now;
                gains = 0;
                priorShift = initial = shift = lag;
            }
            else shift = std::min (shift, lag);

            int64_t decision;
            if (boundary.passed())
            {
                // After a gap neither a large first batch nor a partial gain
                // proves that the original next packet can be read.
                if (boundary.canResumeOriginal (high)) decision = 0;
                else
                {
                    const double untilRestart = at - (double) pending - unread;
                    const bool hold = holdRestart (first, high, speed, boundary.gapEnd.load(), untilRestart);
                    // An updated estimate cannot move the first resumed
                    // sample into the part already emitted as a gap.
                    const double residual = hold ? -(double) pending : std::round (shift);
                    decision = -(int64_t) std::max (residual, std::floor (unread - at));
                }
            }
            else if (first)
            {
                const bool candidate = high - latest <= 0.050 * wire && initial > 0.300 * wire;
                decision = candidate ? PauseBoundary::undecided : 0;
            }
            else
            {
                // Before D a recovering line can still use all the original
                // samples. Keep the existing jitter allowance and slope test.
                const bool advancing = shift <= 0.300 * wire || initial - shift > 0.025 * wire;
                if (now - checkpoint >= 0.100)
                {
                    gains = priorShift - shift > 0.001 * wire ? gains + 1 : 0;
                    priorShift = shift;
                    checkpoint = now;
                }
                const bool uncertain = now - candidateTime < 0.020 || gains >= 3 || lag - shift > 0.025 * wire;
                decision = advancing ? 0 : uncertain ? PauseBoundary::undecided : -std::llround (shift);
            }
            // A finishing take may already have frozen this boundary.
            boundary.shift.compare_exchange_strong (pending, decision);
        }
        latest = high;
        lastTime = now;
        if (boundary.shift.load() >= 0)
        {
            // Retain the pre-stall leading edge even if the device is silent
            // for longer than the history used by the oscillator estimate.
            const auto& point = best.time >= 0 ? best : history[(windows + history.size() - 1) % history.size()];
            const auto lag = point.lead * wire + (now - point.time) * (speed - wire) - (latest - now * wire);
            before = now - (point.time >= 0 && lag > 0 && lag < 0.050 * wire ? lag / speed : 0.0);
        }
    }
};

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
        bool read (uint64_t at, uint64_t id, Packet* out) const noexcept
        {
            if (frame.load (std::memory_order_acquire) != at) return false;
            const auto state = users.fetch_add (1, std::memory_order_acquire);
            const bool valid = ! (state & writing) && request == id && frame == at;
            if (valid && out) *out = pcm;
            users.fetch_sub (1, std::memory_order_release);
            return valid;
        }
    };
    std::array<Slot, 2048> slots;
    Slot& at (uint64_t frame) noexcept { return slots[(frame / framesPerPacket) % slots.size()]; }
    const Slot& at (uint64_t frame) const noexcept { return slots[(frame / framesPerPacket) % slots.size()]; }
    mutable std::atomic<uint64_t> cursor { 0 };
    std::atomic<uint64_t> latest { 0 };
    uint32_t wire = 0;
    ArrivalClock clock;

    std::array<PauseBoundary, 32> ends {};
    PauseBoundary& boundary (unsigned s) noexcept { return ends[s % ends.size()]; }
    const PauseBoundary& boundary (unsigned s) const noexcept { return ends[s % ends.size()]; }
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
    plan.packets->wire = wire;
    plan.wire = wire;
    reader.prepare (rate, maxBlock, wire);
    segment = 0;
    spans.resize ((size_t) RawPlan::delay (rate) + 2); // even one-frame callbacks
    ready.store (0); peak.store (0);
    for (auto& p : receivedPeaks) p.store (0);
}

void CollabRawPlayout::approve (uint64_t requestId) noexcept
{
    if (web || approved.load() == requestId) return;
    ready.store (0);
    peak.store (0);
    for (auto& p : receivedPeaks) p.store (0);
    if (plan.packets)
    {
        plan.packets->latest.store (0);
        plan.packets->cursor.store (0);
    }
    approved.store (requestId);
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
        slot.pcm = input;
        slot.frame.store (h.firstFrame, std::memory_order_release);
    }
    slot.users.fetch_sub (RawPackets::Slot::writing, std::memory_order_release);
    if (publish)
    {
        packets.latest.store (std::max (packets.latest.load(), h.firstFrame + framesPerPacket));
        const auto hold = [] (std::atomic<float>& cell, float level)
        {
            float held = cell.load();
            while (held < level && ! cell.compare_exchange_weak (held, level)) {}
        };
        for (int ch = 0; ch < channels; ++ch) hold (receivedPeaks[ch], levels[ch]);
        hold (peak, std::max (levels[0], levels[1]));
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
    ratio = wire / rate;
    storage.resize ((lm_asrc_size (channels) + sizeof (double) - 1) / sizeof (double));
    asrc = reinterpret_cast<lm_asrc*> (storage.data());
    lm_asrc_init (asrc, channels, wire, rate);
    plc.prepare (rate);
    output.resize ((size_t) block * channels);
    fadeFrames = std::max (1, (int) std::lround (0.005 * rate));
    reset();
}

void RawReader::prime (const RawPackets& packets, uint64_t request, double first, uint64_t stop, uint64_t deadline) noexcept
{
    const auto whole = (uint64_t) first;
    next = whole - whole % framesPerPacket;
    position = framesPerPacket;
    // Restore FIR history for a take starting mid-packet. This is exclusively
    // the pre-chain PCM of this request, even if the monitor used PLC.
    constexpr int taps = 32;
    std::array<float, taps * channels> prior {};
    int offset = taps;
    for (uint64_t end = whole; offset > 0 && end > 0;)
    {
        const auto start = (end - 1) / framesPerPacket * framesPerPacket;
        const int n = std::min (offset, (int) (end - start));
        offset -= n; // walk backwards in the destination as well as the source
        if (start < stop && ! packets.boundary (segment).missed (start) && packets.fetch (start, request, packet, deadline))
            std::copy_n (packet.data() + (end - start - n) * channels, n * channels,
                         prior.data() + offset * channels);
        end -= n;
    }
    lm_asrc_prime (asrc, first - whole, prior.data(), taps);
    plc.reset();
    gap = 0; history = false; initialized = true;
}

RawReader::Result RawReader::render (const RawPackets& packets, uint64_t request, const RawSpan& reservation,
                                     float* left, float* right, bool publishCursor, uint64_t deadline) noexcept
{
    auto span = reservation;
    const auto& boundary = packets.boundary (span.segment);
    const double step = ratio * (1 + span.ppm * 1.e-6);
    const auto shift = boundary.resolve (span.first + (span.frames - 1) * step, packets.latest, packets.wire, deadline);
    const auto stop = shift ? boundary.stop.load() : UINT64_MAX;
    if (shift > 0)
    {
        // Previously queued reservations can straddle the restart. Consume
        // the old segment up to the first output sample on the new side.
        const auto until = std::ceil ((stop + (double) shift - span.first) / step);
        if (until < span.frames)
        {
            const int prefix = (int) std::max (0.0, until);
            Result a;
            if (prefix)
            {
                auto before = span;
                before.frames = prefix;
                a = render (packets, request, before, left, right, publishCursor, deadline);
            }
            span.first += prefix * step - shift;
            span.frames -= prefix;
            ++span.segment;
            auto b = render (packets, request, span, left + prefix, right + prefix, publishCursor, deadline);
            return { a.concealed + b.concealed, a.silent + b.silent, a.missingPackets + b.missingPackets,
                     std::max (a.longest, b.longest) };
        }
    }
    Result result;
    int skip = 0;
    if (! initialized || span.realign || span.segment != segment)
    {
        const bool resumed = initialized && span.segment != segment;
        segment = span.segment;
        prime (packets, request, span.first, stop, deadline);
        skip = (int) ((uint64_t) span.first % framesPerPacket);
        fade = span.realign ? 2 * fadeFrames : resumed ? fadeFrames : 0;
    }
    lm_asrc_set_correction_ppm (asrc, span.ppm);
    for (int made = 0; made < span.frames;)
    {
        if (position == framesPerPacket)
        {
            if (publishCursor)
            {
                // Only the device reader publishes the deadline. A prolonged
                // stall may resume at the last packet, even after D elapsed.
                const auto& source = packets.clock;
                const auto ceiling = source.now - source.lastTime > 0.300 ? std::min (stop, source.latest) : stop;
                if (shift < 0 && next >= stop) boundary.gapEnd.store (next + framesPerPacket);
                packets.cursor.store (std::min (next + framesPerPacket, ceiling));
            }
            real = next < stop && ! boundary.missed (next) && packets.fetch (next, request, packet, deadline);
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
        goodFrames = goodBlocks = buffered = 0;
        started = false;
        reader.reset();
        plan.packets->clock = {};
        plan.packets->boundary (++segment).reset();
        plan.packets->cursor.store (0);
    }
    plan.span = {};
    plan.levels = {};
    if (! request || n <= 0) return {};
    c::PartnerRawBlock block { origin, handle, epoch, web ? 1 : 2, n, left, web ? left : right };
    std::fill_n (left, n, 0.0f);
    std::fill_n (right, n, 0.0f);

    // Peaks describe newly received microphone samples, even when the
    // reservation is ahead of the network or in the middle of a refill.
    for (int ch = 0; ch < channels; ++ch) plan.levels[ch] = receivedPeaks[ch].exchange (0);
    auto& packets = *plan.packets;
    auto& source = packets.clock;
    const auto latest = packets.latest.load();
    const bool advanced = latest > source.latest;
    auto& boundary = packets.boundary (segment);
    const auto unread = buffered && spans[head].segment == segment ? spans[head].first : 0.0;
    source.observe (latest, plan.wire, started, unread, boundary);
    source.estimate (plan.wire, advanced);
    source.now += n / rate;
    // Confirmation can precede the restart (large monitor buffer), or
    // follow it by almost D. Never rewind a still pre-restart reservation.
    const auto shift = boundary.shift.load();
    if (shift > 0 && first >= boundary.stop.load() + (double) shift)
    {
        first -= shift;
        packets.boundary (++segment).reset();
    }

    // A block is reserved in sender coordinates and read D device frames
    // later. The monitor supplies only the initial position and phase error.
    if (! started)
    {
        if (! clock.playing) return block;
        first = clock.frame;
    }
    // The only forward seek protects the delayed reader from a ring wrap.
    // Reserve D plus 250 ms of headroom, independently of the monitor.
    const double capacity = (double) packets.slots.size() * framesPerPacket;
    const bool realign = latest - first > capacity - 1.25 * plan.wire;
    if (realign) first = latest - 0.050 * plan.wire;
    const bool following = clock.playing && ! packets.boundary (segment).shift.load();
    const double error = following ? (clock.frame - first) / plan.wire : 0.0;
    // Ignore sub-quarter-ms movement of the monitor within a packet. Slew
    // phase gently and keep the entire resampling correction within one
    // part per thousand, including the measured clock difference.
    const double distance = std::max (0.0, std::abs (error) - 0.00025);
    // Keep normal tracking at 300 ppm. For displacements beyond 100 ms
    // gradually raise the catch-up limit to 900 ppm at 300 ms.
    const double limitPpm = std::clamp (distance * 3000.0, 300.0, 900.0);
    const double correction = std::min (distance * 1.e6 / 20.0, limitPpm);
    const double adjust = std::clamp (std::copysign (correction, error), -1000.0 - source.ppm, 1000.0 - source.ppm);
    const double ppm = source.ppm + adjust;
    errorMs.store (error * 1000.0);
    tracking.store (adjust);
    const double step = ratio * (1.0 + ppm * 1.0e-6);
    if (ready.load() != request)
    {
        const auto complete = [&] (uint64_t begin, uint64_t last)
        {
            for (auto f = begin - begin % framesPerPacket; f <= last; f += framesPerPacket)
                if (! packets.at (f).read (f, request, nullptr)) return false;
            return true;
        };
        const auto last = (uint64_t) (first + (n - 1) * step);
        const bool present = clock.playing && last < latest && complete ((uint64_t) first, last);
        // If the raw path is later than the monitor, verify actual consecutive
        // microphone frames at the arrival edge instead of waiting for a
        // future reservation to be filled before it has even been transmitted.
        const auto required = (uint64_t) std::ceil (0.020 * plan.wire);
        const bool behind = clock.playing && last >= latest && latest >= required
                         && complete (latest - required, latest - 1);
        if (! present && ! behind) goodFrames = goodBlocks = 0;
        if (! started && ! present && ! behind) return block;
        if (present || (behind && advanced))
        {
            goodFrames += present ? n : (int) std::ceil (rate * 0.020);
            if (++goodBlocks >= 2 && goodFrames >= (int) std::ceil (rate * 0.020)) ready.store (request);
        }
    }
    started = true;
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
        const auto q = reader.render (packets, request, part, left + offset, right + offset, true);
        current.realign = false;
        current.first += part.frames * ratio * (1.0 + current.ppm * 1.e-6);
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
