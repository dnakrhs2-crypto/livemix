#include "ThumbnailCache.h"
#include "record/Ffmpeg.h"
#include "support/Platform.h"
#include <algorithm>
extern "C" {
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace gocue::recorder
{
ThumbnailCache::ThumbnailCache(Decoder decode) : decoder(std::move(decode)), worker([this] { run(); }) {}
ThumbnailCache::~ThumbnailCache()
{
    { const std::lock_guard<std::mutex> lock(mutex); stopping = true; queue.clear(); }
    wake.notify_all(); worker.join();
}
bool ThumbnailCache::enqueue(const juce::String& key, Job job)
{
    const std::lock_guard<std::mutex> lock(mutex);
    if (stopping || keys.count(key) || queue.size() >= maximumPending) return false;
    keys.insert(key); queue.push_back({key, std::move(job)}); wake.notify_one(); return true;
}
void ThumbnailCache::setRecording(bool on)
{
    { const std::lock_guard<std::mutex> lock(mutex); if (recording == on) return; recording = on; }
    wake.notify_all();
}
bool ThumbnailCache::mayRun() const { const std::lock_guard<std::mutex> lock(mutex); return !recording && !stopping; }
std::size_t ThumbnailCache::pending() const { const std::lock_guard<std::mutex> lock(mutex); return queue.size(); }
bool ThumbnailCache::request(const juce::String& key, const juce::File& file, unsigned Fs, std::int64_t sample, bool priority)
{
    if (key.isEmpty() || !Fs || sample < 0 || file.getFileName().containsIgnoreCase(".recording.")) return false;
    const auto jobKey = key + "@" + juce::String(sample);
    const std::lock_guard<std::mutex> lock(mutex);
    if (stopping || cache.count(jobKey) || keys.count(jobKey)) return false;
    if (queue.size() >= maximumPending)
    {
        if (!priority) return false;
        keys.erase(queue.back().key); queue.pop_back();
    }
    const auto gen = generation;
    Job job = [this, key, jobKey, file, Fs, sample, gen](const auto& checkpoint)
    {
        const auto cancelled = [&]
        {
            if (checkpoint()) return true;
            const std::lock_guard<std::mutex> guard(mutex); return gen != generation;
        };
        const auto frames = decoder ? decoder(file, Fs, {sample}, cancelled) : decodePoints(file, Fs, {sample}, cancelled);
        const std::lock_guard<std::mutex> guard(mutex);
        if (gen != generation || stopping) { ++counters.stale; return; }
        for (const auto& frame : frames)
        {
            if (frame.width <= 0 || frame.height <= 0 || frame.width > 640 || frame.height > 360
                || frame.rgb.size() != std::size_t(frame.width) * frame.height * 3 || frame.rgb.size() > maximumBytes) continue;
            while (!cache.empty() && counters.bytes + frame.rgb.size() > maximumBytes)
            {
                const auto oldest = std::min_element(cache.begin(), cache.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
                counters.bytes -= oldest->second.frame->rgb.size(); cache.erase(oldest); ++counters.evictions;
            }
            auto value = std::make_shared<const ThumbnailFrame>(frame);
            cache.emplace(jobKey, Cached{key, sample, std::move(value), ++access}); counters.bytes += frame.rgb.size();
            counters.frames = cache.size(); counters.peakBytes = (std::max)(counters.peakBytes, counters.bytes); break;
        }
    };
    keys.insert(jobKey);
    if (priority) queue.push_front({jobKey, std::move(job)}); else queue.push_back({jobKey, std::move(job)});
    wake.notify_one(); return true;
}
std::shared_ptr<const ThumbnailFrame> ThumbnailCache::nearest(const juce::String& key, std::int64_t sample)
{
    const std::lock_guard<std::mutex> lock(mutex);
    Cached* best = nullptr;
    for (auto& item : cache) if (item.second.sourceKey == key
        && (!best || std::abs(item.second.requested - sample) < std::abs(best->requested - sample))) best = &item.second;
    if (!best) { ++counters.misses; return {}; }
    ++counters.hits; best->used = ++access; return best->frame;
}
std::shared_ptr<const ThumbnailFrame> ThumbnailCache::at(const juce::String& key, Sample sample)
{
    const std::lock_guard<std::mutex> lock(mutex);
    for (auto& item : cache)
    {
        auto& c = item.second;
        if (c.sourceKey == key && c.frame->sample <= sample && sample < c.frame->endSample)
        { ++counters.hits; c.used = ++access; return c.frame; }
    }
    ++counters.misses; return {};
}
Sample ThumbnailCache::frameSample(Sample sample, unsigned Fs, FrameRate fps)
{
    if (sample < 0) throw std::invalid_argument("Negative thumbnail source sample");
    auto frame = sampleToFrame(sample, Fs, fps);
    // Near INT64_MAX the nearest frame boundary can be unrepresentable even
    // though the containing frame and the source sample are both valid.
    try { if (frameToSample(frame, Fs, fps) > sample) --frame; }
    catch (const std::overflow_error&) { --frame; }
    return frameToSample(frame, Fs, fps);
}
void ThumbnailCache::invalidate()
{
    const std::lock_guard<std::mutex> lock(mutex); ++generation;
    for (const auto& r : queue) keys.erase(r.key);
    queue.clear(); cache.clear(); counters.bytes = counters.frames = 0;
    wake.notify_all();
}
ThumbnailCache::Stats ThumbnailCache::stats() const
{ const std::lock_guard<std::mutex> lock(mutex); auto s = counters; s.pending = queue.size(); return s; }
void ThumbnailCache::run()
{
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    for (;;)
    {
        Request r;
        { std::unique_lock<std::mutex> lock(mutex); wake.wait(lock, [&] { return stopping || (!recording && !queue.empty()); });
          if (stopping) break; r = std::move(queue.front()); queue.pop_front(); }
        try
        {
            r.job([this]
            {
                // Preserve the unfinished strip across a new recording. Returning
                // early would leave its dedup key published with only partial data.
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this] { return stopping || !recording; }); return stopping;
            });
        }
        catch (...) { /* Rebuildable cache failure never fails an original. */ }
        { const std::lock_guard<std::mutex> lock(mutex); keys.erase(r.key); }
    }
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
}
std::vector<ThumbnailFrame> ThumbnailCache::decode(const juce::File& file, unsigned Fs, const std::function<bool()>& yield)
{ return decodePoints(file, Fs, {}, yield); }
std::vector<ThumbnailFrame> ThumbnailCache::decodePoints(const juce::File& file, unsigned Fs,
    const std::vector<std::int64_t>& samples, const std::function<bool()>& yield)
{
    if (!Fs || Fs > 768000 || file.getFileName().containsIgnoreCase(".recording.") || yield()) return {};
    AVFormatContext* input = nullptr;
    ffCheck(avformat_open_input(&input, file.getFullPathName().toRawUTF8(), nullptr, nullptr), "Open thumbnail");
    const std::unique_ptr<AVFormatContext, void(*)(AVFormatContext*)> owner(input, [](auto* p) { avformat_close_input(&p); });
    ffCheck(avformat_find_stream_info(input, nullptr), "Read thumbnail streams");
    const auto stream = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0); ffCheck(stream, "Find thumbnail video");
    const auto* codec = avcodec_find_decoder(input->streams[stream]->codecpar->codec_id);
    const std::unique_ptr<AVCodecContext, void(*)(AVCodecContext*)> ctx(avcodec_alloc_context3(codec), [](auto* p) { avcodec_free_context(&p); });
    ffCheck(avcodec_parameters_to_context(ctx.get(), input->streams[stream]->codecpar), "Thumbnail parameters"); ctx->thread_count = 1;
    ffCheck(avcodec_open2(ctx.get(), codec, nullptr), "Thumbnail decoder");
    auto packet = ffPacket(); auto frame = ffFrame(); std::vector<ThumbnailFrame> result;
    const auto* st = input->streams[stream]; const auto duration = st->duration > 0 ? st->duration : 0;
    const auto count = samples.empty() ? std::size_t{12} : (std::min)(samples.size(), maximumPending);
    for (std::size_t i = 0; i < count && !yield(); ++i)
    {
        const auto origin = st->start_time == AV_NOPTS_VALUE ? 0 : st->start_time;
        const auto sample = samples.empty() ? av_rescale_q(duration * std::int64_t(i) / 12, st->time_base, AVRational{1, int(Fs)}) : samples[i];
        if (sample < 0) continue;
        // Seek backward, then compare in the SAME rounded sample coordinates as
        // VideoIndex. Rounding the query to a PTS and taking the next frame both
        // cross frame boundaries and lose the final partial frame.
        const auto target = origin + av_rescale_q_rnd(sample, AVRational{1, int(Fs)}, st->time_base, AV_ROUND_DOWN);
        if (av_seek_frame(input, stream, target, AVSEEK_FLAG_BACKWARD) < 0) break; avcodec_flush_buffers(ctx.get());
        auto chosen = ffFrame(); Sample begin = -1, end = -1; bool finished = false;
        while (!yield() && !finished)
        {
            const auto read = av_read_frame(input, packet.get());
            const bool draining = read == AVERROR_EOF;
            if (read < 0 && !draining) ffCheck(read, "Read thumbnail packet");
            if ((draining || packet->stream_index == stream) && avcodec_send_packet(ctx.get(), draining ? nullptr : packet.get()) >= 0)
                while (avcodec_receive_frame(ctx.get(), frame.get()) == 0)
                {
                    const auto pts = frame->best_effort_timestamp;
                    if (pts == AV_NOPTS_VALUE) continue;
                    const auto first = av_rescale_q(pts - origin, st->time_base, AVRational{1, int(Fs)});
                    if (first > sample) { end = first; finished = true; break; }
                    av_frame_unref(chosen.get()); ffCheck(av_frame_ref(chosen.get(), frame.get()), "Retain containing thumbnail frame");
                    begin = first;
                    end = frame->duration > 0 ? av_rescale_q(pts - origin + frame->duration, st->time_base, AVRational{1, int(Fs)}) : first;
                    if (sample < end) { finished = true; break; }
                }
            av_packet_unref(packet.get());
            if (draining) break;
        }
        if (begin >= 0 && begin <= sample && sample < end && !yield())
        {
            ThumbnailFrame thumb; thumb.sample = begin; thumb.endSample = end;
            thumb.rgb.resize(std::size_t(thumb.width * thumb.height * 3));
            const std::unique_ptr<SwsContext, void(*)(SwsContext*)> scaler(sws_getContext(chosen->width, chosen->height, AVPixelFormat(chosen->format), thumb.width, thumb.height, AV_PIX_FMT_RGB24, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr), sws_freeContext);
            if (!scaler) throw std::runtime_error("Thumbnail scaler unavailable");
            std::uint8_t* pixels[] = {thumb.rgb.data()}; int strides[] = {thumb.width * 3};
            sws_scale(scaler.get(), chosen->data, chosen->linesize, 0, chosen->height, pixels, strides);
            result.push_back(std::move(thumb));
        }
    }
    return result;
}
}
