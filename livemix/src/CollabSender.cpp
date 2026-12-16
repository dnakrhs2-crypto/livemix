#include "CollabSender.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>

namespace gocue::livemix::collab
{
CollabSender::CollabSender() : event (CreateEventW (nullptr, FALSE, FALSE, nullptr)) {}
CollabSender::~CollabSender() { if (event != nullptr) CloseHandle (event); }

void CollabSender::prepare (double rate, int maxBlock, uint32_t wireRate)
{
    if (! isValidWireRate (wireRate)) return;
    capacity = 1;
    while (capacity < (uint64_t) std::max (rate * 2.0, maxBlock * 2.0)) capacity *= 2;
    fifo.assign ((size_t) capacity * channels, 0.0f);
    rawFifo.assign (fifo.size(), 0.0f);
    tickets.assign ((size_t) capacity, 0);
    read.store (0); write.store (0); packetFill = 0;
    asrc = rawAsrc = nullptr;
    historyFrames = 0;
    if (rate != wireRate)
    {
        asrcStorage.resize ((lm_asrc_size (channels) + sizeof (double) - 1) / sizeof (double));
        asrc = reinterpret_cast<lm_asrc*> (asrcStorage.data());
        lm_asrc_init (asrc, channels, rate, wireRate);
        rawStorage.resize (asrcStorage.size());
        rawAsrc = reinterpret_cast<lm_asrc*> (rawStorage.data());
        lm_asrc_init (rawAsrc, channels, rate, wireRate);
        historyFrames = lm_asrc_align_clock_and_clear_history (rawAsrc, asrc);
    }
    setRawRequests ({});
}

void CollabSender::resetSession() noexcept
{
    nextFrame = 0; publishedFrame.store (0); packetFill = 0;
    read.store (0); write.store (0); overruns.store (0);
    if (asrc != nullptr) lm_asrc_reset (asrc);
    setRawRequests ({});
}

void CollabSender::setRawRequests (const contracts::RawKeys& keys) noexcept
{
    if (keys[0] == subscribers[0].key && keys[1] == subscribers[1].key) return;
    const auto previous = subscribers;
    subscribers = {};
    if (keys[0].requestId == 0)
    {
        captureTicket.store (0, std::memory_order_release);
        rawStart = 0; rawAligned = false;
        if (rawAsrc) lm_asrc_reset (rawAsrc);
        rawL.fill (0); rawR.fill (0);
        return;
    }

    const auto ticket = ++ticketCounter;
    bool continuing = false;
    for (size_t n = 0; n < keys.size() && keys[n].requestId; ++n)
    {
        auto& s = subscribers[n];
        s.key = keys[n]; s.since = ticket;
        for (const auto& old : previous)
            if (s.key == old.key) { s = old; continuing = true; }
    }
    if (! continuing) { rawStart = ticket; rawAligned = false; }
    // If the device clock is already running, exclude the initial FIR span.
    // A continuing subscriber retains its warmup and the current partial packet.
    for (auto& s : subscribers)
        if ((continuing || write.load() != 0) && s.since == ticket) s.warmup = historyFrames;
    captureTicket.store (ticket, std::memory_order_release);
}

void CollabSender::push (const float* left, const float* right, int frames, RawInput raw) noexcept
{
    if (frames <= 0 || capacity == 0) return;
    const auto w = write.load (std::memory_order_relaxed);
    const auto r = read.load (std::memory_order_acquire);
    if ((uint64_t) frames > capacity - (w - r)) { overruns.fetch_add (1); return; }
    for (int i = 0; i < frames; ++i)
    {
        const auto index = (size_t) ((w + i) & (capacity - 1)) * channels;
        fifo[index] = left != nullptr ? left[i] : 0.0f;
        fifo[index + 1] = right != nullptr ? right[i] : 0.0f;
        tickets[index / channels] = raw.ticket;
        if (raw.ticket != 0)
        {
            rawFifo[index] = raw.left ? raw.left[i] : 0.0f;
            rawFifo[index + 1] = raw.right ? raw.right[i] : 0.0f;
        }
    }
    write.store (w + frames, std::memory_order_release);
    if (event != nullptr) SetEvent (event);
}

void CollabSender::drain (const Sink& sink)
{
    drainPaired ([&] (const Header& h, const uint8_t* p, const contracts::RawAudioView&) { sink (h, p); });
}

void CollabSender::drainPaired (const PairedSink& sink)
{
    auto r = read.load (std::memory_order_relaxed);
    const auto w = write.load (std::memory_order_acquire);
    if (capacity == 0) return;
    uint64_t spanEnd = r, ticket = 0;
    for (;;)
    {
        const auto index = r & (capacity - 1);
        int available = (int) std::min (w - r, capacity - index);
        // The upsampler may still emit a buffered phase after the last input.
        if (! available) ticket = r ? lastInputTicket : 0;
        if (rawStart && available)
        {
            // Bound each ASRC call by a subscription boundary, including buffered input.
            if (r == spanEnd)
            {
                ticket = tickets[(size_t) index];
                int span = 1;
                while (span < available && tickets[(size_t) index + span] == ticket) ++span;
                spanEnd = r + span;
            }
            available = (int) (spanEnd - r);
        }
        const bool raw = rawStart && ticket >= rawStart;
        if (raw && rawAsrc && ! rawAligned)
        {
            lm_asrc_align_clock_and_clear_history (rawAsrc, asrc);
            rawAligned = true;
        }
        const auto* input = fifo.data() + (size_t) index * channels;
        int used = 0, made = 0;
        const int wanted = framesPerPacket - packetFill;
        if (asrc != nullptr)
            made = lm_asrc_process (asrc, input, available, &used, converted.data(), wanted);
        else
        {
            made = used = std::min (available, wanted);
            std::copy_n (input, made * channels, converted.data());
        }
        if (raw)
        {
            const auto* mic = rawFifo.data() + (size_t) index * channels;
            if (rawAsrc)
            {
                int consumed = 0;
                const int produced = lm_asrc_process (rawAsrc, mic, available, &consumed, rawConverted.data(), wanted);
                jassert (consumed == used && produced == made);
                if (consumed != used || produced != made) { rawAligned = false; ticket = 0; }
            }
            else std::copy_n (mic, made * channels, rawConverted.data());
        }
        if (rawStart)
            for (auto& s : subscribers)
            {
                if (! s.key.requestId) continue;
                const bool current = ticket >= s.since;
                const bool eligible = current && s.warmup == 0;
                if (made) s.complete = eligible && (! packetFill || s.complete);
                if (current) s.warmup = std::max (0, s.warmup - used);
            }
        if (used) lastInputTicket = ticket;
        r += used;
        for (int i = 0; i < made; ++i)
        {
            if (raw)
            {
                rawL[(size_t) packetFill] = rawConverted[(size_t) i * 2];
                rawR[(size_t) packetFill] = rawConverted[(size_t) i * 2 + 1];
            }
            packetL[(size_t) packetFill] = converted[(size_t) i * 2];
            packetR[(size_t) packetFill++] = converted[(size_t) i * 2 + 1];
        }
        if (packetFill == framesPerPacket)
        {
            std::array<uint8_t, audioBytes> payload;
            packPcm24 (payload.data(), packetL.data(), packetR.data(), framesPerPacket);
            Header h; h.firstFrame = nextFrame; h.frames = framesPerPacket; h.payloadBytes = audioBytes;
            h.seq = (uint32_t) (nextFrame / framesPerPacket);
            contracts::RawAudioView view;
            std::array<uint8_t, audioBytes> rawPayload;
            size_t count = 0;
            for (const auto& s : subscribers) if (s.complete) view.keys[count++] = s.key;
            if (count)
            {
                packPcm24 (rawPayload.data(), rawL.data(), rawR.data(), framesPerPacket);
                view.pcm = rawPayload.data();
            }
            sink (h, payload.data(), view);
            nextFrame += framesPerPacket; publishedFrame.store (nextFrame, std::memory_order_relaxed);
            packetFill = 0;
        }
        if (used == 0 && made == 0) break;
    }
    read.store (r, std::memory_order_release);
}
}
