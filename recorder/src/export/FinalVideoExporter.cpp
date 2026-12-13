#include "FinalVideoExporter.h"
#include "H264StreamCopy.h"
#include "playback/VideoPlaybackEngine.h"
#include "record/NvencEncoder.h"
#include "record/ReferenceMixWriter.h"
#include "support/Platform.h"
#include <d3d11.h>
#include <dxgi1_2.h>
extern "C"
{
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>

namespace gocue::recorder
{
struct FinalMp4Writer::State
{
    juce::File path;
    DurableFile file;
    AVFormatContext* format = nullptr;
    AVIOContext* io = nullptr;
    AVRational bases[2]{};
    std::int64_t position = 0, lastDts[2]{AV_NOPTS_VALUE, AV_NOPTS_VALUE};
    std::uint64_t packets[2]{};
    bool owned = false, finished = false;
    juce::String ioError;
    State(juce::File p, FileIoFaultAdapter* f) : path(std::move(p)), file(f) {}
    ~State()
    {
        if (format) { format->pb = nullptr; avformat_free_context(format); }
        if (io) { av_freep(&io->buffer); avio_context_free(&io); }
        file.close(); if (owned && !finished) path.deleteFile();
    }
    static int write(void* opaque, const std::uint8_t* bytes, int count)
    {
        auto& s = *static_cast<State*>(opaque);
        try
        {
            exportRequire(count >= 0 && s.position >= 0 && std::uint64_t(s.position) <= s.file.writtenBytes(), "MP4 파일의 쓰기 위치가 올바르지 않습니다.");
            const auto patch = (std::min)(std::uint64_t(count), s.file.writtenBytes() - std::uint64_t(s.position));
            if (patch) exportCheck(s.file.writeAt(std::uint64_t(s.position), bytes, static_cast<std::size_t>(patch)));
            if (patch < std::uint64_t(count)) exportCheck(s.file.write(bytes + patch, static_cast<std::size_t>(std::uint64_t(count) - patch)));
            s.position += count; return count;
        }
        catch (const std::exception& e) { s.ioError = juce::String::fromUTF8(e.what()); return AVERROR(EIO); }
    }
    static std::int64_t seek(void* opaque, std::int64_t offset, int origin)
    {
        auto& s = *static_cast<State*>(opaque); const auto size = static_cast<std::int64_t>(s.file.writtenBytes());
        if (origin & AVSEEK_SIZE) return size;
        origin &= ~AVSEEK_FORCE;
        if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) return AVERROR(EINVAL);
        const auto base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? s.position : size;
        if (offset < -base || offset > size - base) return AVERROR(EINVAL);
        s.position = base + offset; return s.position;
    }
    void checkIo() { exportCheck(file.status()); if (io) ffCheckLocalized(io->error, "내보낼 MP4 파일을 처리할 수 없습니다."); }
    void append(const AVPacket& p, int stream)
    {
        exportRequire(!finished && p.pts != AV_NOPTS_VALUE && p.dts != AV_NOPTS_VALUE && p.duration > 0
            && (lastDts[stream] == AV_NOPTS_VALUE || p.dts > lastDts[stream]), "내보낼 MP4 패킷이나 디코딩 시각이 올바르지 않습니다.");
        auto packet = ffPacket(); ffCheckLocalized(av_packet_ref(packet.get(), &p), "최종 MP4 패킷을 준비할 수 없습니다.");
        av_packet_rescale_ts(packet.get(), bases[stream], format->streams[stream]->time_base); packet->stream_index = stream; packet->pos = -1;
        const auto result = av_interleaved_write_frame(format, packet.get()); checkIo(); ffCheckLocalized(result, "최종 MP4의 영상과 오디오를 합칠 수 없습니다.");
        lastDts[stream] = p.dts; ++packets[stream];
    }
};
FinalMp4Writer::FinalMp4Writer(juce::File partial, const AVCodecContext& video, const AVCodecContext& audio, FileIoFaultAdapter* faults,
                               int clockwiseRotation)
    : state(std::make_unique<State>(std::move(partial), faults))
{
    auto& s = *state;
    exportRequire(s.path.getFileName().endsWith(".partial") && !s.path.exists() && video.codec_type == AVMEDIA_TYPE_VIDEO
        && audio.codec_id == AV_CODEC_ID_AAC && audio.sample_rate == 48000 && audio.ch_layout.nb_channels == 2, "최종 MP4에는 새 임시 파일, 영상, 48kHz 스테레오 AAC가 필요합니다.");
    exportCheck(s.path.getParentDirectory().createDirectory()); exportCheck(s.file.open(s.path, DurableFile::OpenMode::createNew)); s.owned = true;
    ffCheckLocalized(avformat_alloc_output_context2(&s.format, nullptr, "mp4", nullptr), "내보낼 일반 MP4를 준비할 수 없습니다.");
    for (const auto* c : {&video, &audio})
    {
        auto* stream = avformat_new_stream(s.format, nullptr); if (!stream) throw std::bad_alloc();
        stream->id = stream->index + 1; stream->time_base = c->time_base; s.bases[stream->index] = c->time_base;
        ffCheckLocalized(avcodec_parameters_from_context(stream->codecpar, c), "최종본의 코덱 설정을 복사할 수 없습니다.");
        if (c == &video) { stream->avg_frame_rate = c->framerate; setDisplayRotation(*stream->codecpar, clockwiseRotation); }
    }
    s.format->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED; s.format->max_interleave_delta = 250000;
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(65536)); if (!buffer) throw std::bad_alloc();
    s.io = avio_alloc_context(buffer, 65536, 1, &s, nullptr, State::write, State::seek);
    if (!s.io) { av_free(buffer); throw std::bad_alloc(); }
    s.io->seekable = AVIO_SEEKABLE_NORMAL; s.format->pb = s.io; s.format->flags |= AVFMT_FLAG_CUSTOM_IO;
    Dictionary options; options.set("use_editlist", "1"); options.set("movie_timescale", "48000");
    const auto result = avformat_write_header(s.format, &options.value); s.checkIo(); ffCheckLocalized(result, "일반 MP4의 헤더를 쓸 수 없습니다.");
    exportRequire(!av_dict_count(options.value), "최종 MP4에 적용하지 못한 설정이 있습니다.");
}
FinalMp4Writer::~FinalMp4Writer() = default;
void FinalMp4Writer::video(const AVPacket& p) { state->append(p, 0); }
void FinalMp4Writer::audio(const AVPacket& p) { state->append(p, 1); }
void FinalMp4Writer::finish()
{
    auto& s = *state; exportRequire(!s.finished && s.packets[0] && s.packets[1], "내용이 없거나 이미 마무리된 최종 MP4는 마무리할 수 없습니다.");
    const auto result = av_write_trailer(s.format); avio_flush(s.io); s.checkIo(); ffCheckLocalized(result, "일반 MP4를 마무리할 수 없습니다.");
    exportCheck(s.file.flushData()); exportCheck(s.file.close()); s.finished = true;
}

namespace
{
void useD3D11Decoder(AVCodecContext& codec)
{
    codec.hw_device_ctx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!codec.hw_device_ctx) throw std::bad_alloc();
    auto* device = reinterpret_cast<AVHWDeviceContext*>(codec.hw_device_ctx->data);
    auto* gpu = static_cast<AVD3D11VADeviceContext*>(device->hwctx);
    ComPtr<IDXGIFactory1> factory; checkHr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "내보내기용 DXGI를 준비할 수 없습니다.");
    ComPtr<IDXGIAdapter1> selected;
    for (UINT n = 0;; ++n)
    {
        ComPtr<IDXGIAdapter1> adapter; const auto hr = factory->EnumAdapters1(n, &adapter); if (hr == DXGI_ERROR_NOT_FOUND) break;
        checkHr(hr, "내보내기용 그래픽 장치를 찾을 수 없습니다."); DXGI_ADAPTER_DESC1 desc{}; checkHr(adapter->GetDesc1(&desc), "내보내기용 그래픽 장치 정보를 읽을 수 없습니다.");
        if (desc.VendorId == 0x10de && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { selected = adapter; break; }
    }
    exportRequire(selected != nullptr, "NVIDIA D3D11VA 장치를 사용할 수 없습니다. 소프트웨어 디코딩은 지원하지 않습니다.");
    D3D_FEATURE_LEVEL level{}; const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    checkHr(D3D11CreateDevice(selected.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, 2, D3D11_SDK_VERSION, &gpu->device, &level, &gpu->device_context), "내보내기용 D3D11VA 장치를 만들 수 없습니다.");
    ffCheckLocalized(av_hwdevice_ctx_init(codec.hw_device_ctx), "내보내기용 D3D11VA를 초기화할 수 없습니다.");
    codec.get_format = [](AVCodecContext*, const AVPixelFormat* f)
    { for (; *f != AV_PIX_FMT_NONE; ++f) if (*f == AV_PIX_FMT_D3D11) return *f; return AV_PIX_FMT_NONE; };
}

void downloadNv12(const AVFrame& decoded, AVFrame& nv12)
{
    av_frame_unref(&nv12);
    nv12.format = AV_PIX_FMT_NV12;
    ffCheckLocalized(av_hwframe_transfer_data(&nv12, &decoded, 0), "D3D11VA의 NV12 영상을 내려받을 수 없습니다.");
    exportRequire(nv12.format == AV_PIX_FMT_NV12 && nv12.width == 1920 && nv12.height == 1080, "내보낼 NV12 영상의 구성이 올바르지 않습니다.");
    nv12.color_range = AVCOL_RANGE_MPEG; nv12.colorspace = AVCOL_SPC_BT709;
    nv12.color_primaries = AVCOL_PRI_BT709; nv12.color_trc = AVCOL_TRC_BT709;
}

// Rotate luma samples and interleaved UV pairs on their respective grids.
// The destination starts black. A quarter turn only writes its centre strip.
template<int plane>
void rotatePlane(const AVFrame& src, AVFrame& dst, int clockwise)
{
    constexpr int bytes = plane == 0 ? 1 : 2;
    const int w = src.width / bytes, h = src.height / bytes;
    const int width = clockwise == 180 ? w : h;
    const int left = (dst.width / bytes - width) / 2;
    for (int y = 0; y < dst.height / bytes; ++y)
    {
        auto* row = dst.data[plane] + y * dst.linesize[plane] + left * bytes;
        for (int x = 0; x < width; ++x)
        {
            const int sx = clockwise == 180 ? w - 1 - x : clockwise == 90 ? y : w - 1 - y;
            const int sy = clockwise == 180 ? h - 1 - y : clockwise == 90 ? h - 1 - x : x;
            std::memcpy(row + x * bytes, src.data[plane] + sy * src.linesize[plane] + sx * bytes, bytes);
        }
    }
}

// Round-11 index, containment and IDR/sequential-decode plan; an export-only
// NV12 endpoint because IVideoFrameDecoder exposes opaque display BGRA textures.
class ExportDecoder
{
public:
    ExportDecoder(std::shared_ptr<const VideoIndex> index, int outputRotation, const AVFrame& black)
        : source(std::move(index)), turn((source->rotation - outputRotation + 360) % 360)
    {
        if (turn)
        {
            rotated.reset(av_frame_clone(&black));
            if (!rotated) throw std::bad_alloc();
            if (turn != 180)
            {
                // Fit 16:9 to the coded frame's height before turning it.
                // 1080 * 9/16 rounds to 608 on the 4:2:0 chroma grid.
                scaler.reset(sws_alloc_context());
                if (!scaler) throw std::bad_alloc();
                scaled = ffFrame();
                scaled->format = black.format; scaled->width = black.height; scaled->height = 608;
                ffCheckLocalized(av_frame_copy_props(scaled.get(), &black), "내보낼 NV12 영상의 구성이 올바르지 않습니다.");
            }
        }
        input.openCamera(*source);
        const auto* decoder = avcodec_find_decoder(AV_CODEC_ID_H264); exportRequire(decoder != nullptr, "H.264 디코더를 사용할 수 없습니다.");
        codec.reset(avcodec_alloc_context3(decoder)); if (!codec) throw std::bad_alloc();
        ffCheckLocalized(avcodec_parameters_to_context(codec.get(), input.p->streams[source->stream]->codecpar), "내보낼 H.264 설정을 복사할 수 없습니다.");
        useD3D11Decoder(*codec);
        codec->thread_count = 1; codec->err_recognition = AV_EF_EXPLODE;
        ffCheckLocalized(avcodec_open2(codec.get(), decoder, nullptr), "내보내기용 D3D11VA 디코더를 열 수 없습니다.");
    }
    const AVFrame& frame(std::size_t target, const ExportControl& control)
    {
        control.checkpoint(); exportRequire(source->current(), "내보낼 영상 소재가 변경되었습니다.");
        if (last && *last == target) return rotated ? *rotated : *nv12;
        const auto plan = playbackDecodePlan(*source, target, last);
        if (plan.fromIdr)
        {
            ffCheckLocalized(av_seek_frame(input.p, source->stream, source->packets.at(plan.firstPacket).pts, AVSEEK_FLAG_BACKWARD), "내보낼 영상의 IDR 프레임으로 이동할 수 없습니다.");
            avcodec_flush_buffers(codec.get()); draining = false;
        }
        for (;;)
        {
            control.checkpoint(); exportRequire(source->current(), "디코딩 중 내보낼 영상 소재가 변경되었습니다.");
            const int received = avcodec_receive_frame(codec.get(), decoded.get());
            if (received == 0)
            {
                exportRequire(decoded->format == AV_PIX_FMT_D3D11 && !decoded->decode_error_flags, "내보내기용 D3D11VA 디코딩에 실패했거나 다른 디코딩 방식으로 전환되었습니다.");
                const auto pts = decoded->best_effort_timestamp;
                exportRequire(pts != AV_NOPTS_VALUE && pts <= source->packets.at(target).pts, "내보내기 디코더가 색인에 있는 프레임을 찾지 못했습니다.");
                if (plan.convert(pts, *source))
                {
                    downloadNv12(*decoded, *nv12);
                    last = target; av_frame_unref(decoded.get());
                    if (!rotated) return *nv12;
                    if (scaled)
                        ffCheckLocalized(sws_scale_frame(scaler.get(), scaled.get(), nv12.get()), "내보낼 NV12 영상의 구성이 올바르지 않습니다.");
                    const auto& picture = scaled ? *scaled : *nv12;
                    ffCheckLocalized(av_frame_make_writable(rotated.get()), "인코딩 화면 버퍼를 참조할 수 없습니다.");
                    rotatePlane<0>(picture, *rotated, turn);
                    rotatePlane<1>(picture, *rotated, turn);
                    return *rotated;
                }
                av_frame_unref(decoded.get()); continue;
            }
            if (received != AVERROR(EAGAIN)) { ffCheckLocalized(received, "내보낼 소재의 프레임을 받을 수 없습니다."); throw std::runtime_error("요청한 내보내기 프레임 전에 소재가 끝났습니다."); }
            exportRequire(!draining, "내보내기 디코더를 마무리했지만 프레임이 나오지 않았습니다.");
            for (;;)
            {
                control.checkpoint(); const auto read = av_read_frame(input.p, packet.get());
                if (read == AVERROR_EOF) { ffCheckLocalized(avcodec_send_packet(codec.get(), nullptr), "내보낼 소재의 디코딩을 마무리할 수 없습니다."); draining = true; break; }
                ffCheckLocalized(read, "내보낼 소재의 패킷을 읽을 수 없습니다.");
                if (packet->stream_index == source->stream)
                { const auto sent = avcodec_send_packet(codec.get(), packet.get()); av_packet_unref(packet.get()); ffCheckLocalized(sent, "내보낼 소재의 패킷을 디코딩할 수 없습니다."); break; }
                av_packet_unref(packet.get()); // reference AAC never enters export PCM
            }
        }
    }
private:
    std::shared_ptr<const VideoIndex> source;
    const int turn;
    FramePtr scaled, rotated;
    std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler{nullptr, sws_freeContext};
    ExportInput input; CodecPtr codec;
    FramePtr decoded = ffFrame(), nv12 = ffFrame(); PacketPtr packet = ffPacket();
    std::optional<std::size_t> last; bool draining = false;
};
bool camera(TrackKind kind) { return kind == TrackKind::cam1 || kind == TrackKind::cam2; }

struct CameraSource
{
    std::shared_ptr<const VideoIndex> index;
    juce::String copyIncompatibility;
    Sample copied = 0, encoded = 0;
};
struct VideoRun
{
    CameraSource* source;
    std::size_t firstPacket;
    Sample frames;
    bool copy;
};

struct VideoPlan
{
    std::vector<VideoRun> runs;
    int rotation;
};

VideoPlan planVideoRuns(const ExportJob& job, TrackKind cameraTrack, std::map<Id, CameraSource>& sources,
                        const ExportControl& control)
{
    std::vector<VideoRun> runs;
    std::optional<int> rotation;
    CameraSource* source = nullptr;
    std::size_t first = 0;
    Sample count = 0;
    const auto finishRun = [&]
    {
        Sample prefix = count;
        if (source)
        {
            // One MP4 matrix per camera. Only an actual output frame can set it.
            if (!rotation) rotation = source->index->rotation;
            if (source->index->rotation != *rotation)
                source->copyIncompatibility = "Source display rotation differs from output";
            if (source->copyIncompatibility.isEmpty())
                prefix = Sample(framesBeforeIdr(*source->index, first, std::size_t(count)));
        }
        if (prefix) runs.push_back({source, first, prefix, false});
        if (prefix < count) runs.push_back({source, first + std::size_t(prefix), count - prefix, true});
    };
    for (Sample n = 0; n < job.range.frameCount; ++n)
    {
        control.checkpoint();
        const auto mapping = FinalVideoExporter::mappingAt(job, cameraTrack, n);
        auto* next = mapping.black() ? nullptr : &sources.at(mapping.assetId);
        const auto k = next ? next->index->frameAt(mapping.sourceSample) : 0;
        if (next != source || (next && k != first + std::size_t(count)))
        {
            finishRun();
            source = next;
            first = k;
            count = 0;
        }
        ++count;
    }
    finishRun();
    return {std::move(runs), rotation.value_or(0)};
}
}
AudioSourceMask FinalVideoExporter::audioSource(const ExportJob& job, const juce::String& choice)
{
    using K = AudioSourceMask::Kind;
    if (choice == "mix") return {K::microphoneMix};
    if (choice.startsWith("mic:"))
    {
        const auto value = choice.substring(4); exportRequire(value.length() == 1 && value[0] >= '1' && value[0] <= '8', "Microphone selection must be mic:1..8");
        for (const auto& t : job.snapshot.tracks) if (t.kind == TrackKind::mic && t.microphoneIndex == value.getIntValue() - 1) return {K::microphone, t.trackId};
        throw std::runtime_error("Selected microphone lane does not exist");
    }
    if (choice.startsWith("import:"))
    {
        const auto id = choice.substring(7); AudioSourceMask result{K::completedAudio, {}, id};
        for (const auto& t : job.snapshot.tracks) if (t.kind == TrackKind::importAudio)
            for (const auto& c : job.plan().activeClips) if (c.trackId == t.trackId && c.assetId == id)
            {
                exportRequire(result.trackId.isEmpty() || result.trackId == t.trackId, "Imported asset is on multiple lanes; choose an explicit track mask"); result.trackId = t.trackId;
            }
        exportRequire(result.trackId.isNotEmpty(), "Selected import has no active edited clips"); return result;
    }
    throw std::runtime_error("Audio selection must be mix, mic:2 or import:<asset ID>");
}
void FinalVideoExporter::validateSelection(const ExportJob& j, const FinalExportSelection& selection)
{
    using K = AudioSourceMask::Kind;
    exportRequire(camera(selection.video), "카메라 트랙을 하나 선택하세요.");
    exportRequire(std::any_of(j.plan().tracks.begin(), j.plan().tracks.end(), [&](const auto& t) { return t.kind == selection.video; }), "선택한 카메라 트랙이 없습니다.");
    const auto& m = selection.audio;
    exportRequire(m.kind == K::microphoneMix || m.kind == K::microphone || m.kind == K::completedAudio, "최종본에 사용할 오디오 소스 세 가지 중 하나를 선택하세요.");
    if (m.kind == K::microphoneMix) exportRequire(m.trackId.isEmpty() && m.assetId.isEmpty(), "마이크 전체 믹스에는 다른 오디오 소스를 함께 지정할 수 없습니다.");
    else
    {
        const auto it = std::find_if(j.plan().tracks.begin(), j.plan().tracks.end(), [&](const auto& t) { return t.trackId == m.trackId; });
        exportRequire(it != j.plan().tracks.end() && it->kind == (m.kind == K::microphone ? TrackKind::mic : TrackKind::importAudio), "선택한 오디오 트랙이 없거나 종류가 맞지 않습니다.");
        if (m.kind == K::microphone) exportRequire(m.assetId.isEmpty(), "마이크 트랙을 선택하세요.");
        else
        {
            const auto* a = j.snapshot.media->findAsset(m.assetId);
            exportRequire(a && a->kind == AssetKind::importAudio && a->originalFormat.channels >= 1 && a->originalFormat.channels <= 2,
                "완성 오디오는 모노·스테레오만 지원합니다. 선택한 소재가 없거나 채널이 3개 이상입니다.");
            exportRequire(std::any_of(j.plan().activeClips.begin(), j.plan().activeClips.end(), [&](const auto& c) { return c.trackId == m.trackId && c.assetId == m.assetId; }), "완성 오디오에 활성 타임라인 클립이 있어야 합니다.");
        }
    }
    exportRequire(j.snapshot.Fs >= 8000 && (j.snapshot.fps == FrameRate{30, 1} || j.snapshot.fps == FrameRate{60, 1}), "최종본은 프로젝트 30/60 fps, 샘플레이트 8kHz 이상이어야 합니다.");
}
ExportVideoMapping FinalVideoExporter::mappingAt(const ExportJob& job, TrackKind kind, Sample n)
{
    exportRequire(camera(kind) && n >= 0 && n < job.range.frameCount, "내보낼 카메라나 프레임이 올바르지 않습니다.");
    ExportVideoMapping m; m.outputFrame = n; m.timelineSample = frameToSample(job.range.firstFrame + n, job.snapshot.Fs, job.snapshot.fps);
    for (const auto& t : job.plan().tracks) if (t.kind == kind) for (const auto& s : t.spans)
        if (!s.isGap() && m.timelineSample >= s.timeline.start && m.timelineSample - s.timeline.start < s.timeline.length)
    {
        m.assetId = s.assetId; m.clipId = s.clipId; m.sourceSample = s.sourceIn + (m.timelineSample - s.timeline.start);
        m.sourceFrame = RenderPlanCompiler::sourceUnitAt(s, m.timelineSample, true); return m;
    }
    return m;
}

juce::var FinalVideoExporter::verify(const juce::File& file, Sample frames, Sample projectSamples, std::uint32_t Fs,
                                    FrameRate fps, ExportControl& control, const ExportVerificationObserver& observer, AVCodecID expectedVideo,
                                    const std::function<void(Sample)>& videoProgress)
{
    control.checkpoint(); const auto validAudio = rescaleRound(projectSamples, 48000, Fs);
    exportRequire(frames > 0 && validAudio > 0, "최종본 검증 길이가 올바르지 않습니다.");
    ExportInput input; ffCheckLocalized(avformat_open_input(&input.p, file.getFullPathName().toRawUTF8(), nullptr, nullptr), "저장 전 최종본을 다시 열 수 없습니다.");
    ffCheckLocalized(avformat_find_stream_info(input.p, nullptr), "최종본의 스트림을 읽을 수 없습니다."); exportRequire(input.p->nb_streams == 2, "최종 MP4에는 스트림이 정확히 2개 있어야 합니다.");
    const int vi = av_find_best_stream(input.p, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0), ai = av_find_best_stream(input.p, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    exportRequire(vi >= 0 && ai >= 0 && vi != ai, "최종 MP4에는 영상 1개와 오디오 1개가 있어야 합니다.");
    const auto* vs = input.p->streams[vi]; const auto* as = input.p->streams[ai];
    exportRequire(vs->codecpar->codec_id == expectedVideo && as->codecpar->codec_id == AV_CODEC_ID_AAC
        && as->codecpar->profile == AV_PROFILE_AAC_LOW && as->codecpar->sample_rate == 48000 && as->codecpar->ch_layout.nb_channels == 2,
        "최종본의 코덱이나 오디오 형식이 맞지 않습니다.");
    exportRequire(vs->start_time == 0 && as->start_time == 0 && av_compare_ts(vs->duration, vs->time_base, frames, {int(fps.denominator), int(fps.numerator)}) == 0
        && av_compare_ts(as->duration, as->time_base, validAudio, {1, 48000}) == 0, "최종본의 재생 시작점이나 길이가 맞지 않습니다.");
    const bool hardwareVideo = expectedVideo == AV_CODEC_ID_H264;
    if (hardwareVideo)
        exportRequire(vs->codecpar->width == 1920 && vs->codecpar->height == 1080 && vs->codecpar->color_range == AVCOL_RANGE_MPEG
            && vs->codecpar->color_space == AVCOL_SPC_BT709 && vs->codecpar->color_primaries == AVCOL_PRI_BT709 && vs->codecpar->color_trc == AVCOL_TRC_BT709,
            "최종 영상이 1080p BT.709 제한 범위 SDR 형식이 아닙니다.");
    CodecPtr codecs[2];
    for (int i = 0; i < 2; ++i)
    {
        const auto* s = i ? as : vs; const auto* c = avcodec_find_decoder(s->codecpar->codec_id); exportRequire(c != nullptr, "검증용 디코더를 사용할 수 없습니다.");
        codecs[i].reset(avcodec_alloc_context3(c)); if (!codecs[i]) throw std::bad_alloc();
        ffCheckLocalized(avcodec_parameters_to_context(codecs[i].get(), s->codecpar), "최종본 검증용 디코더를 준비할 수 없습니다.");
        codecs[i]->thread_count = 1; codecs[i]->err_recognition = AV_EF_EXPLODE; codecs[i]->pkt_timebase = s->time_base;
        if (i == 0 && hardwareVideo) useD3D11Decoder(*codecs[i]);
        ffCheckLocalized(avcodec_open2(codecs[i].get(), c, nullptr), "최종본 전체 디코딩 검증을 시작할 수 없습니다.");
    }
    Sample videoFrames = 0, audioCursor = 0, decodedAudio = 0, videoPackets = 0, audioPackets = 0;
    Sample firstAudioPts = AV_NOPTS_VALUE, lastAudioEnd = AV_NOPTS_VALUE, priming = 0;
    auto packet = ffPacket(); auto decoded = ffFrame();
    auto nv12 = hardwareVideo && observer.video ? ffFrame() : FramePtr{};
    const auto receive = [&](int which, bool draining)
    {
        for (;;)
        {
            control.checkpoint(); const auto code = avcodec_receive_frame(codecs[which].get(), decoded.get());
            if (code == AVERROR_EOF) return;
            if (code == AVERROR(EAGAIN)) { exportRequire(!draining, "검증용 디코더가 파일 끝까지 읽지 못했습니다."); return; }
            ffCheckLocalized(code, "최종본 전체를 디코딩할 수 없습니다."); exportRequire(!decoded->decode_error_flags, "최종본에서 손상된 프레임이 발견되었습니다.");
            const auto pts = decoded->best_effort_timestamp; exportRequire(pts != AV_NOPTS_VALUE, "최종본 프레임에 재생 시각이 없습니다.");
            if (!which)
            {
                exportRequire(videoFrames < frames && av_compare_ts(pts, vs->time_base, videoFrames, {int(fps.denominator), int(fps.numerator)}) == 0
                    && decoded->pict_type != AV_PICTURE_TYPE_B, "최종 영상의 프레임 간격이나 B프레임 구성이 맞지 않습니다.");
                exportRequire(!hardwareVideo || decoded->format == AV_PIX_FMT_D3D11, "최종 영상 검증에 D3D11VA 프레임이 필요합니다.");
                if (observer.video)
                {
                    if (nv12)
                    {
                        downloadNv12(*decoded, *nv12);
                        ffCheckLocalized(av_frame_copy_props(nv12.get(), decoded.get()), "검증용 프레임 속성을 복사할 수 없습니다.");
                    }
                    observer.video(videoFrames, nv12 ? *nv12 : *decoded);
                }
                ++videoFrames;
                if (videoProgress && videoFrames % 30 == 0) videoProgress(videoFrames);
            }
            else
            {
                exportRequire(decoded->format == AV_SAMPLE_FMT_FLTP && decoded->ch_layout.nb_channels == 2, "AAC에서 디코딩한 PCM 형식이 올바르지 않습니다.");
                const auto first = av_rescale_q(pts, as->time_base, {1, 48000}), end = first + decoded->nb_samples;
                const auto begin = (std::max)(Sample{0}, first), finish = (std::min)(validAudio, end); decodedAudio += decoded->nb_samples;
                if (begin < finish)
                {
                    exportRequire(begin == audioCursor, "AAC 재생 구간이 비거나 겹칩니다.");
                    if (observer.audio) observer.audio(begin, static_cast<unsigned>(finish - begin),
                        reinterpret_cast<const float*>(decoded->data[0]) + begin - first, reinterpret_cast<const float*>(decoded->data[1]) + begin - first);
                    audioCursor = finish;
                }
            }
            av_frame_unref(decoded.get());
        }
    };
    for (;;)
    {
        control.checkpoint(); const auto read = av_read_frame(input.p, packet.get()); if (read == AVERROR_EOF) break; ffCheckLocalized(read, "최종본 검증용 패킷을 읽을 수 없습니다.");
        const int which = packet->stream_index == vi ? 0 : 1;
        exportRequire(packet->pts != AV_NOPTS_VALUE && packet->pts == packet->dts && packet->duration > 0, "최종본 패킷의 재생 시각·디코딩 시각·길이가 올바르지 않습니다.");
        if (!which)
        {
            exportRequire(av_compare_ts(packet->pts, vs->time_base, videoPackets, {int(fps.denominator), int(fps.numerator)}) == 0, "최종 영상 패킷의 시간 간격이 맞지 않습니다."); ++videoPackets;
        }
        else
        {
            const auto first = av_rescale_q(packet->pts, as->time_base, {1, 48000});
            if (!audioPackets)
            {
                firstAudioPts = first; size_t bytes = 0; const auto* skip = av_packet_get_side_data(packet.get(), AV_PKT_DATA_SKIP_SAMPLES, &bytes);
                if (skip && bytes >= 10) for (unsigned b = 0; b < 4; ++b) priming |= Sample(skip[b]) << (8 * b);
            }
            else exportRequire(first == lastAudioEnd, "AAC 패킷 구간이 비거나 겹칩니다.");
            lastAudioEnd = first + av_rescale_q(packet->duration, as->time_base, {1, 48000}); ++audioPackets;
        }
        auto sent = avcodec_send_packet(codecs[which].get(), packet.get());
        if (sent == AVERROR(EAGAIN)) { receive(which, false); sent = avcodec_send_packet(codecs[which].get(), packet.get()); }
        ffCheckLocalized(sent, "최종본 검증용 패킷을 전달할 수 없습니다."); receive(which, false); av_packet_unref(packet.get());
    }
    for (int i = 0; i < 2; ++i) { ffCheckLocalized(avcodec_send_packet(codecs[i].get(), nullptr), "최종본 검증을 마무리할 수 없습니다."); receive(i, true); }
    exportRequire(videoFrames == frames && videoPackets == frames && audioCursor == validAudio && lastAudioEnd == validAudio
        && firstAudioPts < 0 && priming == -firstAudioPts && decodedAudio >= validAudio && decodedAudio - validAudio < 1024, "최종본 전체 디코딩 수량이나 AAC의 앞뒤 보정 길이가 맞지 않습니다.");
    if (observer.finish) observer.finish();
    control.checkpoint();
    auto result = jsonObject(); jsonSet(result, "verified", true); jsonSet(result, "frameCount", videoFrames); jsonSet(result, "sampleCount", validAudio);
    jsonSet(result, "Fs", 48000); jsonSet(result, "renderedPcmSampleCount", projectSamples); jsonSet(result, "renderedPcmFs", Fs);
    jsonSet(result, "aacPresentationSamples", validAudio); jsonSet(result, "aacDecodedSamples", decodedAudio); jsonSet(result, "aacPhysicalPacketSamples", audioPackets * 1024);
    jsonSet(result, "aacInitialPadding", priming); jsonSet(result, "aacDecodedTailPadding", decodedAudio - validAudio); jsonSet(result, "aacLastPacketEnd", lastAudioEnd);
    jsonSet(result, "presentationStartsAtZero", true); jsonSet(result, "fullDecodeReachedEof", true); return result;
}

juce::var FinalVideoExporter::run(const ExportJob& j, const FinalExportSelection& selection, ExportControl& control,
                                 const ExportVerificationObserver& observer, FileIoFaultAdapter* faults)
{
    ExportActivity::Lease lease(control.activity); control.checkpoint(); validateSelection(j, selection);
    const auto began = std::chrono::steady_clock::now();
    const auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    const auto progress = [&](const char* stage, double fraction)
    {
        control.checkpoint(); if (!control.onProgress) return;
        const auto seconds = elapsed();
        control.onProgress({stage, fraction, seconds, fraction > 0 ? std::optional<double>(seconds * (1 - fraction) / fraction) : std::nullopt});
    };
    progress("prepare", 0);
    auto bindings = TimelineExporter::openSources(j, selection.audio, control);
    ExportAudioRenderer pcm(j, std::move(bindings), selection.audio);
    NvencEncoder encoder({int(j.snapshot.fps.numerator), "p5"}); encoder.open();
    MediaIndex media; std::map<Id, CameraSource> sources;
    for (const auto& t : j.plan().tracks) if (t.kind == selection.video) for (const auto& s : t.spans)
    {
        const auto begin = (std::max)(s.timeline.start, j.range.startSample), end = (std::min)(s.timeline.start + s.timeline.length, j.range.startSample + j.range.sampleCount);
        if (s.isGap() || begin >= end) continue;
        control.checkpoint();
        auto& source = sources[s.assetId];
        if (!source.index)
        {
            const auto* a = j.snapshot.media->findAsset(s.assetId);
            exportRequire(a && a->kind == AssetKind::camera && a->chunks.empty() && isProjectRelativePath(a->relativePath), "카메라를 내보내려면 마무리된 MP4 소재가 필요합니다.");
            source.index = media.openVideo(j.projectDirectory.getChildFile(a->relativePath), j.snapshot.Fs);
            ExportInput input; input.openCamera(*source.index);
            source.copyIncompatibility = h264CopyIncompatibility(*input.p->streams[source.index->stream]->codecpar, encoder.context(), *source.index);
        }
        const auto sourceEnd = s.sourceIn + (end - s.timeline.start);
        exportRequire(sourceEnd <= source.index->length && s.sourceIn + (begin - s.timeline.start) >= 0, "선택한 영상 편집 구간이 디코딩한 소재 길이를 넘었습니다.");
    }
    const auto [runs, rotation] = planVideoRuns(j, selection.video, sources, control);
    ReferenceMixWriter aac(j.snapshot.Fs);
    ExportPublication output(j); const auto finalFile = output.file("final.mp4"), partial = finalFile.getSiblingFile("final.mp4.partial");
    auto black = ffFrame(); black->format = AV_PIX_FMT_NV12; black->width = 1920; black->height = 1080;
    black->colorspace = AVCOL_SPC_BT709; black->color_range = AVCOL_RANGE_MPEG; black->color_primaries = AVCOL_PRI_BT709; black->color_trc = AVCOL_TRC_BT709;
    ffCheckLocalized(av_frame_get_buffer(black.get(), 32), "내보내기용 검은 NV12 화면을 준비할 수 없습니다.");
    for (int p = 0; p < 2; ++p) for (int y = 0; y < (p ? 540 : 1080); ++y) std::memset(black->data[p] + std::size_t(y) * black->linesize[p], p ? 128 : 16, 1920);
    Sample pcmCursor = 0, copiedFrames = 0, blackFrames = 0;
    std::vector<SampleRange> blackRuns;
    // Even at 8 kHz, the last sample in a block is within the muxer's 250 ms interleave window.
    const auto frameSamples = (j.snapshot.Fs + j.snapshot.fps.numerator - 1) / j.snapshot.fps.numerator;
    const auto blockSamples = (std::min)(8192u, j.snapshot.Fs / 4 - frameSamples);
    std::vector<float> left(blockSamples), right(blockSamples), stereo(blockSamples * 2);
    const auto prepareSeconds = elapsed();
    // r10 plain export, including timeline PCM/AAC and muxing in both render paths.
    const auto renderWork = [](Sample frames, Sample copied) { return copied / 3350.0 + (frames - copied) / 148.0; };
    constexpr double verifySecondsPerFrame = 1.0 / 1740;
    Sample plannedCopies = 0;
    for (const auto& run : runs) if (run.copy) plannedCopies += run.frames;
    const auto renderEstimate = renderWork(j.range.frameCount, plannedCopies);
    const auto verifyEstimate = j.range.frameCount * verifySecondsPerFrame;
    const auto totalEstimate = prepareSeconds + renderEstimate + verifyEstimate + .005;
    double copySeconds = 0, encodeSeconds = 0;
    progress("render", prepareSeconds / totalEstimate);
    {
        FinalMp4Writer mux(partial, encoder.context(), aac.context(), faults, rotation);
        const PacketSink videoSink = [&](const AVPacket& p) { control.checkpoint(); mux.video(p); };
        const PacketSink audioSink = [&](const AVPacket& p) { control.checkpoint(); mux.audio(p); };
        const auto renderAudioThrough = [&](Sample audioEnd)
        {
            while (pcmCursor < audioEnd)
            {
                control.checkpoint();
                const auto count = static_cast<unsigned>((std::min)(Sample(blockSamples), j.range.sampleCount - pcmCursor));
                pcm.render(pcmCursor, count, left.data(), right.data());
                for (unsigned s = 0; s < count; ++s) { stereo[std::size_t(s) * 2] = left[s]; stereo[std::size_t(s) * 2 + 1] = right[s]; }
                aac.append(stereo.data(), count, audioSink);
                pcmCursor += count;
            }
        };
        const CameraSource* decoderAsset = nullptr;
        const CameraSource* readerAsset = nullptr;
        std::unique_ptr<ExportDecoder> decoder;
        std::unique_ptr<IndexedPacketReader> reader;
        Sample n = 0;
        bool previousCopied = false;
        for (const auto& run : runs)
        {
            const auto start = elapsed();
            if (run.copy)
            {
                exportRequire(!encoder.hasPendingPackets(), "원본 패킷을 복사하기 전에 NVENC에 대기 패킷이 남았습니다.");
                if (readerAsset != run.source)
                {
                    reader = std::make_unique<IndexedPacketReader>(*run.source->index, encoder.context().time_base);
                    readerAsset = run.source;
                }
                run.source->copied += run.frames;
            }
            else if (run.source)
            {
                if (decoderAsset != run.source)
                {
                    decoder = std::make_unique<ExportDecoder>(run.source->index, rotation, *black);
                    decoderAsset = run.source;
                }
                run.source->encoded += run.frames;
            }
            else
            {
                blackRuns.push_back({n, run.frames});
                blackFrames += run.frames;
            }
            for (Sample i = 0; i < run.frames; ++i, ++n)
            {
                control.checkpoint();
                const auto k = run.firstPacket + std::size_t(i);
                if (run.copy)
                {
                    mux.video(reader->read(k, n, control));
                    ++copiedFrames;
                }
                else
                {
                    const auto& picture = run.source ? decoder->frame(k, control) : *black;
                    encoder.submit(picture, n, videoSink, n == 0 || (i == 0 && previousCopied));
                }
                renderAudioThrough(frameToSample(n + 1, j.snapshot.Fs, j.snapshot.fps));
                if ((n + 1) % 30 == 0) progress("render", (prepareSeconds + renderWork(n + 1, copiedFrames)) / totalEstimate);
            }
            (run.copy ? copySeconds : encodeSeconds) += elapsed() - start;
            previousCopied = run.copy;
        }
        exportRequire(pcmCursor == j.range.sampleCount, "연속된 내보내기 PCM 구간이 빠지거나 중복되어 렌더링되었습니다.");
        encoder.drain(videoSink); aac.finishInput(audioSink); mux.finish();
    }
    const auto renderEnd = elapsed();
    const auto verifyStartEstimate = prepareSeconds + renderEstimate;
    progress("verify", verifyStartEstimate / totalEstimate);
    const auto videoProgress = [&](Sample framesDecoded)
    {
        progress("verify", (verifyStartEstimate + framesDecoded * verifySecondsPerFrame) / totalEstimate);
    };
    auto verification = verify(partial, j.range.frameCount, j.range.sampleCount, j.snapshot.Fs, j.snapshot.fps, control, observer, AV_CODEC_ID_H264, videoProgress);
    const auto verifyEnd = elapsed();
    progress("publish", (verifyStartEstimate + verifyEstimate) / totalEstimate);
    auto f = verification; jsonSet(f, "name", "final.mp4"); jsonSet(f, "videoSource", selection.video == TrackKind::cam1 ? "cam1" : "cam2");
    jsonSet(f, "videoCodec", "h264_nvenc"); jsonSet(f, "decodePath", "Encoded source frames: NVIDIA D3D11VA -> CPU NV12 -> NVENC. Full H.264 verification: NVIDIA D3D11VA.");
    jsonSet(f, "streamCopy", copiedFrames > 0); jsonSet(f, "streamCopyPolicy", "Copy from the first indexed IDR through the end of each compatible contiguous run. Encoded frames include black frames.");
    jsonSet(f, "copiedFrames", copiedFrames); jsonSet(f, "encodedFrames", j.range.frameCount - copiedFrames); jsonSet(f, "blackFrames", blackFrames);
    jsonSet(f, "audioAssetIds", TimelineExporter::assetIds(j, selection.audio));
    juce::Array<juce::var> videoGaps;
    for (const auto& run : blackRuns) { auto gap = jsonObject(); jsonSet(gap, "firstFrame", run.start); jsonSet(gap, "frameCount", run.length); videoGaps.add(gap); }
    jsonSet(f, "videoGaps", videoGaps);
    jsonSet(f, "audioSourceKind", selection.audio.kind == AudioSourceMask::Kind::microphoneMix ? "microphoneMix" : selection.audio.kind == AudioSourceMask::Kind::microphone ? "microphone" : "completedAudio");
    jsonSet(f, "audioTrackId", selection.audio.trackId); jsonSet(f, "audioAssetId", selection.audio.assetId);
    juce::Array<juce::var> ids, copySources;
    for (const auto& [id, source] : sources)
    {
        if (source.copied || source.encoded) ids.add(id);
        auto info = jsonObject(); jsonSet(info, "assetId", id); jsonSet(info, "eligible", source.copyIncompatibility.isEmpty());
        jsonSet(info, "streamCopy", source.copied > 0);
        auto reason = source.copyIncompatibility;
        if (reason.isEmpty()) reason = source.copied ? "Matching SPS/PPS and frame duration" : "No IDR in selected runs";
        jsonSet(info, "reason", reason); jsonSet(info, "copiedFrames", source.copied); jsonSet(info, "encodedFrames", source.encoded);
        copySources.add(info);
    }
    jsonSet(f, "videoAssetIds", ids); jsonSet(f, "streamCopySources", copySources);
    auto aacInfo = aac.toJson(); jsonSet(aacInfo, "source", "One continuous selected timeline PCM render; independent audio clip edits retained"); jsonSet(f, "aac", aacInfo);
    auto stages = jsonObject(); jsonSet(stages, "prepare", prepareSeconds); jsonSet(stages, "render", renderEnd - prepareSeconds);
    jsonSet(stages, "verify", verifyEnd - renderEnd); jsonSet(f, "stageSeconds", stages);
    jsonSet(f, "copyRunSeconds", copySeconds); jsonSet(f, "encodeRunSeconds", encodeSeconds);
    jsonSet(f, "publishTiming", "Through staging verified media, before manifest write and atomic directory rename");
    juce::Array<juce::var> files{f};
    output.commit(files, control, faults, [&] { jsonSet(stages, "publish", elapsed() - verifyEnd); });
    auto result = j.manifest(files); const auto seconds = elapsed();
    jsonSet(result, "elapsedSeconds", seconds); jsonSet(result, "effectiveFps", double(j.range.frameCount) / seconds);
    jsonSet(result, "speedMeasurement", "Preparation, indexed H.264 copy or NVENC encoding with timeline AAC, full decode verification and durable publication");
    // Publication succeeded: a late cancellation/progress callback cannot turn the
    // completed output into a cancelled job or cause its removal.
    if (control.onProgress) try { control.onProgress({"complete", 1, seconds, 0.0}); } catch (...) {}
    return result;
}
}
