#include "CollabRawPlayout.h"
#include "CollabPlayout.h"
#include <algorithm>
#include <cmath>

namespace gocue::livemix::collab
{
namespace c = contracts;
CollabRawPlayout::CollabRawPlayout (uint32_t source, uint32_t stream, bool mono, uint64_t studioHandle,
                                    const CollabRawPlayout* previous)
    : origin (source), epoch (stream), web (mono), handle (studioHandle),
      totals (previous ? previous->totals : std::make_shared<Totals>()),
      epochChanges (previous ? previous->epochChanges + 1 : 0)
{
    if (web) approved.store (handle);
}

void CollabRawPlayout::prepare (double deviceRate, int maxBlock)
{
    rate = deviceRate;
    releaseFrames = std::max (1, (int) std::lround (rate * 0.005));
    slots = std::make_unique<Slot[]> (CollabPlayout::slotCount);
    output.resize ((size_t) maxBlock * channels);
    plc.prepare (rate);
    current = gap = 0;
    ready.store (0); cursor.store (0); peak.store (0);
}

void CollabRawPlayout::approve (uint64_t requestId) noexcept
{
    if (! web && approved.load() != requestId) approved.store (requestId);
}

bool CollabRawPlayout::push (const c::HeaderV2& h, const uint8_t* pcm, uint64_t request) noexcept
{
    if (! slots || ! pcm || ! request || request != approved.load() || h.origin != origin || h.streamEpoch != epoch
        || ! validHeaderV2 (h) || (web ? h.kind != c::Kind::audio || h.flags != c::Flags::monoPcm16
                                      : h.kind != c::Kind::rawAudio || h.flags != c::Flags::stereoPcm24)) return false;
    if (h.firstFrame < cursor.load()) { ++totals->late; return false; }
    auto& slot = slots[(h.firstFrame / framesPerPacket) % CollabPlayout::slotCount];
    auto expected = slot.state.load (std::memory_order_acquire);
    if (expected == 1 || ! slot.state.compare_exchange_strong (expected, 1, std::memory_order_acquire)) return false;
    if (expected == 2 && slot.request == request && slot.epoch == epoch && slot.frame >= h.firstFrame)
    {
        slot.state.store (2, std::memory_order_release);
        return false;
    }
    slot.frame = h.firstFrame; slot.epoch = epoch; slot.request = request;
    if (web)
    {
        std::array<float, framesPerPacket> mono;
        unpackPcm16 (pcm, mono.data(), framesPerPacket);
        for (size_t i = 0; i < mono.size(); ++i) slot.pcm[2 * i] = slot.pcm[2 * i + 1] = mono[i];
    }
    else unpackPcm24 (pcm, slot.pcm.data(), framesPerPacket);
    slot.state.store (2, std::memory_order_release);
    if (h.firstFrame < cursor.load())
    {
        expected = 2;
        if (slot.state.compare_exchange_strong (expected, 0, std::memory_order_acquire))
        {
            ++totals->late;
            return false;
        }
    }
    return true;
}

void CollabRawPlayout::begin (uint64_t request, int frames) noexcept
{
    if (current != request)
    {
        current = request;
        started = delivered = false; gap = 0;
        lastOutput = {};
        refill (false, false);
    }
    block = { origin, handle, epoch, web ? 1 : 2, frames };
    waitingFrames = 0; recovering = false;
}

void CollabRawPlayout::refill (bool loss, bool discard) noexcept
{
    if (discard)
        for (size_t i = 0; i < CollabPlayout::slotCount; ++i)
        {
            unsigned expected = 2;
            slots[i].state.compare_exchange_strong (expected, 0, std::memory_order_acquire);
        }
    if (! loss) { plc.reset(); haveHistory = false; }
    releaseTail = lastOutput; lastInput = {}; packet.fill (0);
    release = ! loss && releaseTail != std::array<float, 2> {} ? releaseFrames : 0;
    real = false; fadeIn = framesPerPacket; goodFrames = goodBlocks = 0;
}

void CollabRawPlayout::load (uint64_t frame, int skip) noexcept
{
    cursor.store (frame + framesPerPacket);
    auto& slot = slots[(frame / framesPerPacket) % CollabPlayout::slotCount];
    unsigned expected = 2;
    started = true; real = false;
    if (slot.state.compare_exchange_strong (expected, 1, std::memory_order_acquire))
    {
        real = slot.request == current && slot.epoch == epoch && slot.frame == frame;
        if (real) packet = slot.pcm;
        slot.state.store (real ? 0 : 2, std::memory_order_release);
    }
    if (! real)
    {
        ++totals->missingPackets;
        for (int i = 0; i < framesPerPacket; ++i)
            for (int ch = 0; ch < channels; ++ch)
                packet[(size_t) i * channels + ch] = lastInput[(size_t) ch] * (1.0f - (float) (i + 1) / framesPerPacket);
        fadeIn = framesPerPacket;
    }
    else
        for (int i = skip; i < framesPerPacket && fadeIn > 0; ++i)
        {
            const float gain = 1.0f - (float) --fadeIn / framesPerPacket;
            if (! plc.needsRecovery())
                for (int ch = 0; ch < channels; ++ch) packet[(size_t) i * channels + ch] *= gain;
        }
    lastInput = { packet[packet.size() - 2], packet.back() };
}

void CollabRawPlayout::missing (float* dst, int count, bool conceal) noexcept
{
    if (count <= 0) return;
    int covered = 0;
    if (conceal && haveHistory) covered = plc.conceal (dst, count);
    else std::fill_n (dst, count * channels, 0.0f);
    block.concealedFrames += covered;
    block.silentFrames += count - covered;
    if (! started) { waitingFrames += count; return; }
    gap += count;
    const auto ms = 1000.0 * gap / rate;
    if (ms > totals->longestMs.load()) totals->longestMs.store (ms);
}

void CollabRawPlayout::render (int offset, int count) noexcept
{
    if (count <= 0) return;
    auto* dst = output.data() + (size_t) offset * channels;
    lastOutput = { dst[(size_t) count * 2 - 2], dst[(size_t) count * 2 - 1] };
    if (real)
    {
        recovering |= plc.needsRecovery();
        plc.receive (dst, count);
        delivered = haveHistory = true; gap = 0;
    }
    else missing (dst, count, true);
}

void CollabRawPlayout::finishChunk (float* left, float* right, int made, int n, bool loss) noexcept
{
    if (made < n)
    {
        auto* tail = output.data() + (size_t) made * channels;
        missing (tail, n - made, loss);
        if (! loss)
        {
            // Same device release interval, exclusively from this request's own tail.
            for (int i = 0; i < n - made && release > 0; ++i)
            {
                const float gain = (float) --release / releaseFrames;
                for (int ch = 0; ch < channels; ++ch) tail[(size_t) i * channels + ch] = releaseTail[(size_t) ch] * gain;
                if (gain > 0) { ++block.concealedFrames; --block.silentFrames; }
            }
        }
        lastOutput = {};
    }
    for (int i = 0; i < n; ++i)
    {
        left[i] = output[(size_t) i * 2]; right[i] = output[(size_t) i * 2 + 1];
        block.peak = std::max ({ block.peak, std::abs (left[i]), std::abs (right[i]) });
    }
}

c::PartnerRawBlock CollabRawPlayout::finish (float* left, float* right, bool playing) noexcept
{
    block.left = left; block.right = web ? left : right;
    block.available = delivered;
    const int lost = block.concealedFrames + block.silentFrames;
    totals->real += block.frames - lost;
    totals->concealed += block.concealedFrames;
    totals->silence += block.silentFrames - waitingFrames;
    if (! playing || lost != 0 || recovering) goodFrames = goodBlocks = 0;
    else if (ready.load() != current)
    {
        goodFrames += block.frames;
        if (++goodBlocks >= 2 && goodFrames >= (int) std::ceil (rate * 0.020)) ready.store (current);
    }
    float previous = peak.load();
    while (block.peak > previous && ! peak.compare_exchange_weak (previous, block.peak)) {}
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
    const auto count = s.realFrames + s.missingFrames;
    if (count) s.lossPercent = 100.0 * s.missingFrames / count;
    return s;
}
}
