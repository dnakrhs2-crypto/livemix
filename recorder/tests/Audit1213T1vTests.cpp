#include "TestSupport.h"
#include "AudioRenderFixtures.h"
#include "CrashFixtures.h"
#include "audio/RecorderAudioEngine.h"
#include "capture/MfCameraCapture.h"
#include "capture/PreviewRecovery.h"
#include "export/FinalVideoExporter.h"
#include "media/ThumbnailCache.h"
#include "playback/TimelineTransport.h"
#include "record/NvencEncoder.h"
#include "storage/IoHealth.h"
#include "video/PreviewPresenter.h"
#include <chrono>
#include <future>
#include <thread>
#include <tuple>

namespace gocue::recorder
{
namespace
{
using recorder_test::require;

// The synthetic driver advances QPC with the samples. Only the encoder thread
// needs that clock for delivery deadlines. Disk measurements and joins use real time.
std::atomic<Sample> cameraNow{0};
thread_local bool cameraThread = false;
Sample captureQpc() { return cameraThread ? cameraNow.load() : qpcNow(); }

// A small solid NV12 swatch carries each exposure through the real bounded pool.
// Expand to 1080p in the CPU encoder, as required by project/recovery validation.
constexpr int side = 32;
struct SwatchPool : NvencFramePool
{
    explicit SwatchPool(int capacity) : NvencFramePool(capacity, side, side) {}
};

// Let the synthetic driver wait for real prefetch, like the encoder queues
// below. Read only between the prepare future and the finalization launch.
struct ListeningPump : PlaybackProviderPump
{
    ListeningPump(unsigned rate, unsigned block, std::unique_ptr<IPlaybackBlockProvider> source)
        : PlaybackProviderPump(rate, block, std::move(source)) { active = &queue(); }
    ~ListeningPump() { active = nullptr; }
    inline static PlaybackBlockQueue* active = nullptr;
};

// Same CPU H.264 setup as crashFixture::Camera. Reuse the closed one-second
// GOP while the card stays still. A flash or scene change starts a fresh IDR.
// Each selected frame still goes through the packet queue, mux and index.
class CardEncoder
{
public:
    inline static std::atomic<bool> pauseNext{false};
    inline static std::shared_future<void> resume;
    explicit CardEncoder(const NvencProfile& profile) : fps(profile.fps) {}
    void open()
    {
        cameraThread = true;
        const auto* encoder = avcodec_find_encoder_by_name("libopenh264");
        require(encoder != nullptr, "CPU H.264 fixture unavailable");
        codec.reset(avcodec_alloc_context3(encoder));
        require(codec != nullptr, "Allocate CPU H.264");
        codec->width = 1920; codec->height = 1080; codec->pix_fmt = AV_PIX_FMT_YUV420P;
        codec->time_base = {1, fps}; codec->framerate = {fps, 1};
        codec->bit_rate = 1000000; codec->gop_size = fps; codec->max_b_frames = 0;
        codec->thread_count = 1; codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        ffCheck(avcodec_open2(codec.get(), encoder, nullptr), "Open CPU H.264");
        image->format = codec->pix_fmt; image->width = codec->width; image->height = codec->height;
        ffCheck(av_frame_get_buffer(image.get(), 32), "Allocate camera card");
    }
    const AVCodecContext& context() const { return *codec; }
    void submit(const AVFrame& swatch, Sample pts, const PacketSink& sink)
    {
        if (pauseNext.load() && pauseNext.exchange(false)) resume.wait();
        const int y = swatch.data[0][0];
        if (y != luma)
        {
            gop.clear(); first = pts; luma = y;
            ffCheck(av_frame_make_writable(image.get()), "Change card");
            for (int row = 0; row < image->height; ++row)
                std::memset(image->data[0] + row * image->linesize[0], row < 64 ? 128 : y, image->width);
            for (int plane : {1, 2}) for (int row = 0; row < image->height / 2; ++row)
                std::memset(image->data[plane] + row * image->linesize[plane], 128, image->width / 2);
        }
        const auto index = size_t((pts - first) % fps);
        if (index == gop.size())
        {
            image->pts = pts; image->duration = 1;
            image->pict_type = index == 0 ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_P;
            ffCheck(avcodec_send_frame(codec.get(), image.get()), "Submit camera card");
            auto packet = ffPacket();
            ffCheck(avcodec_receive_packet(codec.get(), packet.get()), "Encode camera card");
            require(index || (packet->flags & AV_PKT_FLAG_KEY), "Camera GOP missing IDR");
            gop.push_back(std::move(packet));
        }
        auto& p = *gop.at(index); p.pts = p.dts = pts; p.duration = 1;
        sink(p);
    }
    void drain(const PacketSink&) {}
    juce::var toJson() const { return "CPU H.264 test card"; }
private:
    int fps, luma = -1;
    Sample first = 0;
    CodecPtr codec;
    FramePtr image = ffFrame();
    std::vector<PacketPtr> gop;
};
}
}

// ITakeVideoStream replaces the whole clock/CFR/mux path. Keep that path
// intact here by compiling the controllers with local names and a CPU encoder.
// DubbingController shares the controller state type and supplies timeline audio.
#define TakeController AuditTakeController
#define beforeTakeWorker beforeAuditTakeWorker
#define NvencEncoder CardEncoder
#define NvencFramePool SwatchPool
#define PlaybackProviderPump ListeningPump
#define qpcNow captureQpc
#include "../src/record/TakeController.cpp"
#undef qpcNow
#undef PlaybackProviderPump
#undef NvencFramePool
#undef NvencEncoder
#undef beforeTakeWorker
#define DubbingController AuditDubbingController
#include "../src/record/DubbingController.cpp"
#undef DubbingController
#include "ui/UiState.h"
#undef TakeController

// Only the driver open operations are synthetic. Keep the app's device
// configuration, readiness, auto-start, camera callbacks and playback planning.
namespace audit1213
{
namespace gocue::recorder
{
using namespace ::gocue::recorder;
using TakeController = AuditTakeController;
using DubbingController = AuditDubbingController;

struct RecorderAudioEngine : ::gocue::recorder::RecorderAudioEngine
{
    int ioLatency = 0;
    juce::Result openDevice(const juce::String&, unsigned rate, int frames)
    { return openSynthetic(rate, unsigned(frames), 1, 2, ioLatency, ioLatency); }
};
struct MfCameraCapture : ::gocue::recorder::MfCameraCapture
{
    using Sink = std::function<void(const VideoSurface&)>;
    MfCameraCapture(std::shared_ptr<CaptureTelemetry> t, VideoSurfacePool& pool, Sink callback)
        : ::gocue::recorder::MfCameraCapture(t, pool), deliver(std::move(callback)) {}
    CaptureOpenInfo start(const std::string& link, CameraMode mode, bool)
    {
        id = link == "fixture-cam1" ? 1 : 2;
        return {mode, mode};
    }
    bool finished() const { return false; } // Connected until the driver reports a fault.
    std::uint64_t generation() const { return id; }
    Sink deliver;
    std::uint64_t id = 0;
};
}
#include "../src/app/RecorderSession.cpp"
}

namespace audit1213::gocue::recorder
{
using recorder_test::require;
using recovery::check;
using State = TakeController::State;
constexpr unsigned Fs = 48000;

template<class F> void until(F ready, const char* description)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!ready())
    {
        require(std::chrono::steady_clock::now() < end, description);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

struct RecordingPlacementTestAccess
{
    static MfCameraCapture& camera(RecorderSession& s, unsigned i) { return *s.cameras.at(i)->capture; }
    // As in StabilityTestAccess, inspect the actual playback plan at the handoff
    // to the GPU. No HWND, swap chain or hardware decoder is needed.
    static std::vector<PlaybackVideoClip> playback(RecorderSession& s)
    {
        require(s.planWork.valid() && s.planWork.wait_for(std::chrono::seconds(30)) == std::future_status::ready,
                "Timeline video preparation did not complete");
        auto plan = s.collectPreparedPlan();
        require(plan != nullptr, s.error.toRawUTF8());
        require(plan->error.isEmpty(), plan->error.toRawUTF8());
        return std::move(plan->videos);
    }
};

struct ProjectFolder
{
    juce::File root = crashFixture::directory("audit1213-t1v");
    ~ProjectFolder() { if (!root.deleteRecursively()) std::cerr << "Cleanup failed: " << root.getFullPathName() << '\n'; }
};

Sample available(const MediaAsset& asset)
{
    Sample total = 0;
    for (const auto& r : asset.availableRanges) total += r.length;
    return total;
}

struct Recording : ProjectFolder
{
    RecorderDocument doc;
    RecorderSession session{doc};
    RecorderAudioEngine& audio = session.audioEngine();
    TakeController& take = session.takeController();
    UserSettings settings;
    const unsigned cameras, fps, block;
    const bool nativePosition;
    const int ppm;
    const Sample base = qpcNow();
    Sample position = 0, frame = 0, lastCallback = 0;
    std::uint64_t sequence = 0, xruns = 0;
    std::vector<std::uint8_t> pcm;
    std::vector<float> input, left, right;
    VideoSurface card;
    bool listening = false, heard = false;
    std::array<bool, 2> noSignal{};
    bool freeRunning = false;
    std::array<Sample, 2> claps{-1, -1}; // camera frame numbers
    Sample observedAtStart = -1;
    juce::var report;

    Recording(unsigned count, unsigned rate = 30, unsigned frames = 1024, bool positionValid = true, int drift = 0,
              int ioLatency = 0)
        : cameras(count), fps(rate), block(frames), nativePosition(positionValid), ppm(drift),
          pcm(block * 3), input(block), left(block), right(block)
    {
        doc.newProject("T1v", Fs, {fps, 1});
        check(doc.saveCheckpoint(root.getChildFile("project.recorder")));
        settings.asioDeviceId = "synthetic-native-PCM"; settings.preferredSampleRate = Fs;
        settings.bufferSize = int(block); settings.physicalInputs = {0}; settings.output = {false, 0, 1};
        settings.cameraEnabled = {true, count == 2};
        settings.cameraDeviceIds = {"fixture-cam1", "fixture-cam2"};
        settings.cameraModes.fill("NV12 1920x1080 " + juce::String(fps) + "/1");
        audio.ioLatency = ioLatency;
        check(session.configure(settings));
        until([&] { session.tick(); return !session.configuring(); }, "Connect synthetic devices");
        require(session.error.isEmpty(), session.error.toRawUTF8());
        card.prepare(side, side);
        std::fill_n(card.uv(), side * side / 2, std::uint8_t{128});
        while (position < Fs) advance();
        sync();
        require(session.readyToRecord(), "Device readiness after warm-up");
    }

    // Physical time comes from QPC and the camera, independent of the ASIO
    // oscillator. No skipped callbacks, injected clock fits or forced N0.
    Sample audioQpc(Sample at) const
    { return base + std::llround(double(at) * qpcFrequency() / (Fs * (1.0 + ppm / 1e6))); }
    Sample sampleAtFrame(Sample n) const
    { return std::llround(double(n) * Fs * (1.0 + ppm / 1e6) / fps); }
    void sync()
    {
        until([&]
        {
            const auto s = audio.masterClock().snapshot();
            return s && s->valid && s->observedThroughQpc == lastCallback && audio.clockReady();
        }, "ASIO clock worker did not catch up");
    }
    void expose()
    {
        auto& stamp = card.stamp;
        stamp.frame = std::uint64_t(frame + 1);
        stamp.pts100ns = rescaleRound(frame, 10000000, fps);
        stamp.callback = base + rescaleRound(frame, qpcFrequency(), fps);
        stamp.hasDeviceTimestamp = stamp.deviceTimestampValid = true;
        stamp.deviceTimestamp100ns = std::uint64_t(rescaleRound(stamp.callback, 10000000, qpcFrequency()));
        cameraNow = stamp.callback;
        bool flash = false;
        for (auto n : claps) if (n >= 0 && frame >= n && frame < n + 3) flash = true;
        std::fill_n(card.y(), side * side, std::uint8_t(flash ? 224 : 48));
        ++frame;
        for (unsigned i = 0; i < cameras; ++i)
        {
            if (!session.cameraReady(i) || noSignal[i]) continue;
            // Pace the accelerated source against the production queues. Do
            // not turn a slow CI worker into a simulated USB or disk failure.
            if (!freeRunning) until([&]
            {
                const auto q = take.cameraQueues(i);
                return !q.surfaceCapacity || (q.surfaces < q.surfaceCapacity && q.videoPackets < fps && q.audioPackets < 96);
            }, "Encoder did not consume camera frames");
            auto& cam = RecordingPlacementTestAccess::camera(session, i);
            stamp.generation = cam.generation();
            cam.deliver(card);
        }
    }
    void advance()
    {
        if (listening && (take.state() == State::armed || take.state() == State::recording || take.state() == State::stopping))
        {
            const auto* queue = ListeningPump::active;
            require(queue != nullptr, "Missing timeline listening pump");
            until([&] { return queue->prefetchedFrames() >= 2 * block; }, "Timeline prefetch stalled");
        }
        BlockStamp s{};
        s.flags = latenciesValid | overloadReportingSupported;
        s.inputLatencySamples = s.outputLatencySamples = audio.ioLatency;
        if (nativePosition)
        {
            s.flags |= timeInfoPresent | samplePositionValid | systemTimeValid;
            s.samplePosition = position;
        }
        s.sequence = sequence++; s.bufferIndex = int(s.sequence % 2);
        s.sampleRate = Fs; s.numSamples = block; s.xruns = xruns;
        lastCallback = s.callbackQpc = audioQpc(position);
        cameraNow = lastCallback;
        std::fill(pcm.begin(), pcm.end(), std::uint8_t{0});
        for (auto n : claps) if (n >= 0)
        {
            const auto offset = sampleAtFrame(n) - position;
            if (offset >= 0 && offset < block) WavTrackWriter::packPcm24(0x600000, pcm.data() + 3 * offset);
        }
        NativeInputView view{pcm.data(), 0, 0, nativeFormatForAsio(17)};
        const float* in[]{input.data()}; float* out[]{left.data(), right.data()};
        audio.processBlock(s, &view, 1, in, out, 2);
        if (listening && !heard && audio.startSample() >= 0)
            heard = std::any_of(left.begin(), left.end(), [](float x) { return x != 0; });
        position += block;
        while (sampleAtFrame(frame) < position) expose();
        // The sync worker polls at 10 ms of real time. Let it consume the
        // original stamps before the simulated device laps its bounded queue.
        const auto clock = audio.masterClock().snapshot();
        if (clock && lastCallback - clock->observedThroughQpc > qpcFrequency() / 2)
            until([&] { const auto m = audio.masterClock().snapshot(); return m && m->observedThroughQpc >= lastCallback; },
                  "ASIO observation queue overflow");
    }
    void timeline()
    {
        const auto song = root.getChildFile("backing.wav");
        const std::vector<std::int32_t> samples(Fs * 4, 100000);
        recorder_audio_fixture::writePcm24(song, Fs, samples, 0, Sample(samples.size()));
        AudioImportControl control; std::unique_ptr<PreparedAudioImport> imported;
        check(AudioImport::prepare({song, root, doc.getProject().projectId, Fs, 0}, control, imported));
        check(commitImportedAudio(doc, *imported, control));
        session.enterTimeline(true); session.scrub(0, true);
        until([&] { session.tick(); return !session.busy(); }, "Timeline not ready");
        require(session.showingPlayback(), session.error.toRawUTF8());
        listening = true;
    }
    void begin()
    {
        check(session.record());
        until([&]
        {
            session.tick();
            require(take.state() != State::partialFailure, take.error().toRawUTF8());
            return take.cameraQueues(cameras - 1).surfaceCapacity != 0;
        }, "Prepare live camera sinks");
        do { advance(); } while (take.cameraQueues(0).surfaces == 0);
        sync();
        const auto model = audio.masterClock().snapshot();
        require(model && model->valid, "Missing master at start");
        observedAtStart = model->mapToSample(model->observedThroughQpc).value_or(-1);
        until([&]
        {
            session.tick();
            require(take.state() != State::partialFailure, take.error().toRawUTF8());
            return take.scheduledStart() >= 0 && audio.startCommitted();
        }, "Auto-start did not commit");
        while (audio.startSample() < 0)
        {
            advance(); session.tick();
            require(audio.error() == RecorderAudioEngine::Error::none, "ASIO start failed");
        }
        require(take.state() == State::recording, "Recording was not adopted");
    }
    void recordUntil(Sample end)
    {
        while (position < end)
        {
            advance(); session.tick();
            if (take.state() != State::recording)
            {
                std::cout << "  unexpected stop at " << position << " audioError=" << int(audio.error())
                          << " " << session.error << '\n';
                finish();
                throw std::runtime_error("Recording ended before requested duration");
            }
            require(!audio.referenceFailed(), "AAC worker fell behind accelerated driver");
            if (position % (Fs * 2) < block)
            {
                const auto peaks = audio.peakCache();
                const auto elapsed = position - take.scheduledStart();
                until([&] { return Sample(peaks->snapshot().samples) + Fs >= elapsed; }, "WAV writer fell behind");
            }
        }
    }
    void checkLiveInputs(bool cam1, bool cam2, const char* warning)
    {
        until([&]
        {
            session.tick();
            return take.cameraRecording(0) == cam1 && take.cameraRecording(1) == cam2;
        }, "REC indicators did not follow camera input");
        require(take.state() == State::recording && session.cameraReady(0) && session.cameraReady(1)
                && session.error.isEmpty() && take.warning() == juce::String::fromUTF8(warning),
                "Live signal warning must follow only the silent inputs");
    }
    void checkInputLoss(const char* message) const
    {
        require(take.state() == State::partialFailure && take.inputLossOnly()
                && take.statusText() == juce::String::fromUTF8("일부 자료 저장 · 확인 필요")
                && session.error == juce::String::fromUTF8(message) && !session.error.contains(juce::String::fromUTF8("재시도")),
                "Missing input cannot be recovered by retrying MP4 finalization");
    }
    Sample unplugSecond()
    {
        recordUntil(take.scheduledStart() + 4 * Fs);
        RecordingPlacementTestAccess::camera(session, 1).disconnect();
        session.tick();
        require(take.cameraDisconnected(1) && session.cameraReady(0), "Cam2 disconnect not isolated");
        return audio.acceptedEnd() - audio.startSample();
    }
    const Take& placed() const
    {
        const auto& takes = doc.getProject().media->takes;
        require(!takes.empty(), "No take placed");
        return takes.back();
    }
    const MediaAsset& asset(const Id& id) const
    {
        const auto* a = doc.getProject().media->findAsset(id);
        require(a != nullptr, "Placed asset missing");
        return *a;
    }
    const MediaAsset& camera(unsigned i) const { return asset(i ? placed().cam2AssetId : placed().cam1AssetId); }
    const MediaAsset& mic() const { return asset(placed().microphoneAssetIds.at(0)); }
    void finish()
    {
        until([&] { session.tick(); return take.shutdownComplete(); }, "Finalize take");
        report = take.report();
        const auto& t = placed();
        std::cout << "  " << report["state"].toString() << " samples=" << t.logicalLength
                  << " mic=" << available(mic()) << " cam1=" << available(camera(0));
        if (cameras == 2) std::cout << " cam2=" << available(camera(1));
        std::cout << " warning=" << take.warning() << '\n';
        if (listening) std::cout << "  listening output=" << report["timelineListening"]["submittedSamples"].toString()
                                 << " underruns=" << report["timelineListening"]["underruns"].toString() << '\n';
        for (unsigned i = 0; i < cameras; ++i)
        {
            const auto video = report["cameras"][int(i)]["video"];
            std::cout << "  cam" << i + 1 << " video=" << video["mux"]["videoPackets"].toString()
                      << " AAC=" << video["mux"]["audioPackets"].toString()
                      << " repeats=" << video["cfr"]["repeated"].toString()
                      << " captureLoss=" << video["cfr"]["captureLoss"]["missing"].toString()
                      << " encodeLoss=" << video["cfr"]["encodeLoss"]["missing"].toString()
                      << " surfaceOverflow=" << video["surfaceOverflow"].toString()
                      << " referenceFailed=" << bool(report["cameras"][int(i)]["referenceFailed"])
                      << " disconnected=" << bool(report["cameras"][int(i)]["disconnected"])
                      << " videoFailed=" << bool(video["failed"])
                      << " encoder=" << video["error"].toString() << " mux=" << video["muxError"].toString() << '\n';
        }
        require(available(mic()) == t.logicalLength && t.logicalLength > 0, "Raw microphone incomplete");
        require(!bool(report["audio"]["referenceFailed"]) && Sample(report["audio"]["timingQueueDrops"]) == 0,
                "Unexpected reference or timing loss");
        if (listening)
            require(heard && Sample(report["timelineListening"]["submittedSamples"]) == t.logicalLength,
                    "Timeline audio did not play through the take");
    }
    void stop()
    {
        check(session.stopRecording()); session.enterTimeline(true);
        while (take.state() == State::stopping) { advance(); session.tick(); }
        finish();
    }
    void reopen()
    {
        session.stopPlayback();
        RecoveryReport recovered;
        check(RecoveryScanner().run(root, recovered));
        check(doc.adopt(std::move(recovered.project), root.getChildFile("project.recorder"), recovered.checkpointInfo));
        session.projectChanged(); session.enterTimeline(false);
        if (!recovered.takes.isEmpty())
            std::cout << "  recovery cam2 decoded frames=" << recovered.takes[0]["cameras"][1]["videoFrames"].toString()
                      << " available samples=" << available(camera(1)) << '\n';
    }
};

void longDisconnect()
{
    Recording f(2);
    f.begin();
    const auto lostAt = f.unplugSecond();
    f.recordUntil(f.position + 24 * 60 * Fs);
    f.stop();
    const auto length = f.placed().logicalLength;
    const auto folder = f.root.getChildFile(f.camera(0).relativePath).getParentDirectory();
    const bool finalized = folder.getChildFile("cam2.mp4").existsAsFile();
    const auto before = available(f.camera(1));
    std::cout << "  disconnect at=" << lostAt << " cam2.mp4=" << finalized
              << " cam2.recording.mp4=" << folder.getChildFile("cam2.recording.mp4").existsAsFile() << '\n';
    require(available(f.camera(0)) == length && length >= lostAt + 24 * 60 * Fs,
            "Healthy camera did not continue for 24 minutes");
    f.reopen(); // Retry finalization uses the same scanner and document adoption as Open.
    require(available(f.camera(0)) == length && available(f.mic()) == length, "Retry lost healthy media");
    require(finalized && before >= lostAt - Fs / f.fps && available(f.camera(1)) >= lostAt - Fs / f.fps,
            "Cam2 prefix must be playable after Stop and Retry");
    const auto lastAac = Sample(f.report["cameras"][1]["video"]["mux"]["lastAudioPts"]);
    require(lastAac < lostAt && lastAac + 1024 >= lostAt, "Cam2 AAC must reach and stop at the disconnect");
}

// Find the first bright picture in the actual muxed stream, without using
// either mapper under test to predict which CFR slot received the clap.
Sample flashSample(const VideoIndex& index, Sample around)
{
    struct Input { AVFormatContext* p = nullptr; ~Input() { avformat_close_input(&p); } } in;
    ffCheck(avformat_open_input(&in.p, index.file.getFullPathName().toRawUTF8(), nullptr, nullptr), "Open recorded clap");
    const auto* stream = in.p->streams[index.stream];
    const auto* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    CodecPtr codec(avcodec_alloc_context3(decoder));
    require(decoder && codec, "CPU video decoder");
    ffCheck(avcodec_parameters_to_context(codec.get(), stream->codecpar), "Read recorded AVC parameters");
    codec->thread_count = 1;
    ffCheck(avcodec_open2(codec.get(), decoder, nullptr), "Open AVC decoder");
    const auto first = index.previousIdr(around - Fs);
    ffCheck(av_seek_frame(in.p, index.stream, index.packets.at(first).pts, AVSEEK_FLAG_BACKWARD), "Seek before clap");
    auto packet = ffPacket(); auto frame = ffFrame();
    while (av_read_frame(in.p, packet.get()) >= 0)
    {
        if (packet->stream_index == index.stream)
        {
            ffCheck(avcodec_send_packet(codec.get(), packet.get()), "Submit recorded clap");
            ffCheck(avcodec_receive_frame(codec.get(), frame.get()), "Decode recorded clap");
            const auto sample = av_rescale_q(frame->pts - index.startPts, stream->time_base, {1, int(Fs)});
            if (sample > around + Fs) break;
            if (frame->data[0][100 * frame->linesize[0]] > 160) return sample;
        }
        av_packet_unref(packet.get());
    }
    throw std::runtime_error("No camera flash near microphone clap");
}

void clockDrift()
{
    Recording f(1, 60, 512, true, 100);
    f.timeline(); f.begin();
    f.claps = {f.frame + 2 * f.fps, f.frame + 3598 * f.fps};
    f.recordUntil(f.sampleAtFrame(f.frame + 3600 * f.fps));
    f.stop();
    const auto video = MediaIndex().openVideo(f.root.getChildFile(f.camera(0).relativePath), Fs);
    const auto wav = wavAudioSource(MediaIndex::recordedAudio(f.mic(), f.root, Fs, f.mic().assetId));
    Sample offsets[2]{};
    for (int i : {0, 1})
    {
        const auto mic = f.sampleAtFrame(f.claps[i]) - f.placed().N0;
        float left = 0, right = 0;
        wav->read(mic, 1, &left, &right);
        require(left == .75f, "Clap absent at expected WAV sample");
        const auto picture = flashSample(*video, mic);
        offsets[i] = picture - mic;
        std::cout << "  clap " << i + 1 << " WAV=" << mic << " video=" << picture
                  << " delta_ms=" << offsets[i] * 1000.0 / Fs << '\n';
    }
    require(std::abs(offsets[0]) <= Fs / f.fps && std::abs(offsets[1]) <= Fs / f.fps,
            "Both claps should match the waveform within one project frame");
}

void afterOverload()
{
    Recording f(2, 30, 1024, false);
    while (f.position < 600 * Fs) f.advance();
    f.sync(); f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    const auto device = f.audio.deviceGeneration();
    ++f.xruns; f.advance();
    until([&] { f.session.tick(); return !f.session.recording(); }, "ASIO overload did not end first take");
    f.finish();
    require(f.take.state() == State::partialFailure && f.audio.error() == RecorderAudioEngine::Error::clockDiscontinuity,
            "Expected ASIO overload stop");
    f.session.enterTimeline(false);
    const auto next = f.position + Fs;
    while (f.position < next) f.advance();
    f.sync();
    require(f.audio.deviceGeneration() == device && f.session.readyToRecord(), "Reconnect required");
    f.begin();
    const auto start = f.take.scheduledStart();
    f.recordUntil(start + 60 * Fs - f.block);
    f.sync();
    const auto mapped = f.audio.masterClock().mapToSample(f.lastCallback);
    std::cout << "  next N0=" << start << " ASIO block=" << f.position - f.block
              << " mapped=" << mapped.value_or(-1) << '\n';
    f.stop();
    const auto& t = f.placed();
    require(f.doc.getProject().media->takes.size() == 2 && t.logicalLength >= 60 * Fs
            && t.placementSample == f.doc.getProject().media->takes.front().logicalLength,
            "Second take was not appended from recording tab");
    require(available(f.camera(0)) == t.logicalLength && available(f.camera(1)) == t.logicalLength,
            "Both cameras must follow the next minute of microphone samples");
}

void largeBuffer(int ioLatency)
{
    Recording f(2, 30, 8192, true, 0, ioLatency);
    f.timeline(); f.begin();
    std::cout << "  buffer=" << f.audio.deviceInfo().bufferFrames << " lead=" << f.take.startLeadSamples()
              << " last observed=" << f.observedAtStart << " N0=" << f.take.scheduledStart()
              << " ahead_ms=" << 1000.0 * (f.take.scheduledStart() - f.observedAtStart) / Fs
              << " warning=" << f.take.warning() << '\n';
    f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    f.stop();
    const auto length = f.placed().logicalLength;
    require(available(f.camera(0)) == length && available(f.camera(1)) == length,
            "Supported buffer must preserve both camera tracks during listening");
    for (int i : {0, 1})
        require(Sample(f.report["cameras"][i]["video"]["mux"]["videoPackets"]) == TakeController::frameCount(length, Fs, {30, 1}),
                "Input latency must not extend camera files past the confirmed stop");
}

void delayedEncoder()
{
    Recording f(1);
    f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    // Keep the card and ASIO running for 1.5 seconds of device time while
    // the real encode loop is blocked in submit. A camera cannot wait for it.
    std::promise<void> resume;
    until([&] { return f.take.cameraQueues(0).surfaces <= 2; }, "Camera did not settle before encoder pause");
    CardEncoder::resume = resume.get_future().share();
    CardEncoder::pauseNext = true;
    f.recordUntil(f.position + Fs / f.fps);
    until([] { return !CardEncoder::pauseNext.load(); }, "The encoder did not reach the stall");
    f.freeRunning = true;
    f.recordUntil(f.position + 3 * Fs / 2);
    resume.set_value();
    require(f.take.cameraRecording(0) && f.take.warning().isEmpty(), "An encoder stall is not a camera outage");
    f.freeRunning = false;
    f.claps[0] = f.frame + 2 * f.fps;
    f.recordUntil(f.position + 4 * Fs);
    f.stop();
    const auto& cam = f.camera(0);
    const auto video = f.report["cameras"][0]["video"];
    require(cam.gaps.empty() && available(cam) == f.placed().logicalLength
            && Sample(video["cfr"]["captureLoss"]["missing"]) == 0,
            "Encoder backlog with continuous camera callbacks must not create a signal gap");
    const auto dropped = Sample(video["surfaceOverflow"]);
    require(dropped > 0 && Sample(video["cfr"]["encodeLoss"]["missing"]) == dropped
            && f.placed().state == TakeState::partial, "Rejected frames must remain visible as encoder loss");
    const auto flash = f.sampleAtFrame(f.claps[0]) - f.placed().N0;
    const auto index = MediaIndex().openVideo(f.root.getChildFile(cam.relativePath), Fs);
    require(std::abs(flashSample(*index, flash) - flash) <= Fs / f.fps,
            "Fresh pictures must resume at the original time after an encoder stall");
}

void briefPause()
{
    Recording f(1);
    check(f.doc.setTimebase(Fs, {60, 1}));
    f.begin(); f.recordUntil(f.take.scheduledStart() + 2 * Fs);
    f.noSignal[0] = true; f.recordUntil(f.position + Fs / 5);
    require(f.take.cameraRecording(0) && f.take.warning().isEmpty(), "A brief pause must keep REC without a warning");
    f.noSignal[0] = false; f.recordUntil(f.position + 2 * Fs);
    f.stop();
    require(f.placed().state == TakeState::complete && available(f.camera(0)) == f.placed().logicalLength
            && Sample(f.report["cameras"][0]["video"]["cfr"]["nativeRateConversion"]["repeated"]) > 0,
            "A short pause during 30 to 60 fps conversion must keep the camera complete");
}

void silentSource()
{
    Recording f(2);
    f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    const auto lostAt = f.position - f.take.scheduledStart();
    f.noSignal[0] = true;
    f.recordUntil(f.position + 30 * Fs);
    require(f.session.cameraReady(0), "Capture board unexpectedly disconnected");
    f.checkLiveInputs(false, true, "캠1 영상 입력이 끊겼습니다.");
    f.stop();
    f.checkInputLoss("캠1 영상 입력이 끊긴 구간이 있습니다.");
    f.session.goToStart(); f.session.play();
    const auto plan = RecordingPlacementTestAccess::playback(f.session);
    const auto frozen = std::any_of(plan.begin(), plan.end(), [lostAt](const PlaybackVideoClip& clip)
    { return clip.camera == 0 && clip.mapping.timelineStartSample + clip.mapping.lengthSamples > lostAt + 15 * Fs; });
    std::cout << "  last signal at=" << lostAt << " timeline video 15s later=" << frozen
              << " gaps=" << f.camera(0).gaps.size() << '\n';
    require(available(f.camera(1)) == f.placed().logicalLength, "Cam2 stopped with silent cam1");
    require(f.placed().state == TakeState::partial && !f.camera(0).gaps.empty() && !frozen,
            "Sustained signal loss must leave a gap instead of a complete camera track");
}

void resumedSource()
{
    Recording f(2);
    f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    const auto lostAt = f.sampleAtFrame(f.frame) - f.take.scheduledStart();
    f.noSignal[0] = true; f.recordUntil(f.position + 30 * Fs);
    f.checkLiveInputs(false, true, "캠1 영상 입력이 끊겼습니다.");
    const auto resumedAt = f.sampleAtFrame(f.frame) - f.take.scheduledStart();
    f.claps[0] = f.frame + 8 * f.fps;
    f.noSignal[0] = false; f.recordUntil(f.position + 10 * Fs);
    f.checkLiveInputs(true, true, "");
    f.stop();
    f.checkInputLoss("캠1 영상 입력이 끊긴 구간이 있습니다.");

    const auto length = f.placed().logicalLength;
    const auto& cam = f.camera(0);
    require(f.take.state() == State::partialFailure && f.placed().state == TakeState::partial,
            "A recovered signal must still report the lost interval");
    require(length >= resumedAt + 9 * Fs && available(f.camera(1)) == length && available(f.mic()) == length,
            "Cam2 and the microphone must cover the whole take");
    require(cam.gaps.size() == 1 && cam.availableRanges.size() == 2, "Expected video on both sides of the outage");
    const auto gap = cam.gaps.front();
    const auto end = gap.start + gap.length;
    require(std::abs(gap.start - lostAt) <= 1 && std::abs(end - resumedAt) <= 1
            && cam.availableRanges[0].start == 0 && cam.availableRanges[0].length == gap.start
            && cam.availableRanges[1].start == end && cam.availableRanges[1].length == length - end,
            "Gap must run from the last native frame end to the first returning frame");

    f.session.goToStart(); f.session.play();
    const auto plan = RecordingPlacementTestAccess::playback(f.session);
    const auto resumed = std::find_if(plan.begin(), plan.end(), [end](const PlaybackVideoClip& c)
    { return c.camera == 0 && c.mapping.timelineStartSample == end && c.mapping.sourceIn == end; });
    require(resumed != plan.end() && resumed->source && resumed->mapping.lengthSamples == length - end
            && std::none_of(plan.begin(), plan.end(), [&](const PlaybackVideoClip& c)
            { return c.camera == 0 && c.mapping.timelineStartSample < end
                && c.mapping.timelineStartSample + c.mapping.lengthSamples > gap.start; }),
            "Playback must skip the freeze and resume at the original source offset");
    const auto flash = f.sampleAtFrame(f.claps[0]) - f.placed().N0;
    require(std::abs(flashSample(*resumed->source, flash) - flash) <= Fs / f.fps,
            "The recorded MP4 must contain fresh pictures after the outage");
    const ExportJob job(f.doc.getProject(), f.root);
    const auto after = FinalVideoExporter::mappingAt(job, TrackKind::cam1, 41 * f.fps);
    require(FinalVideoExporter::mappingAt(job, TrackKind::cam1, 18 * f.fps).black()
            && !FinalVideoExporter::mappingAt(job, TrackKind::cam2, 18 * f.fps).black()
            && after.assetId == cam.assetId && after.sourceSample == after.timelineSample,
            "Export must black out only the missing camera interval and preserve timing");
}

void repeatedSignalLoss()
{
    Recording f(2);
    check(f.doc.setTimebase(Fs, {60, 1}));
    f.timeline(); f.begin();
    std::array<SampleRange, 3> expected{};
    Sample start = 0;
    for (auto& range : expected)
    {
        f.noSignal[0] = false; f.recordUntil(f.position + 2 * Fs);
        f.checkLiveInputs(true, true, "");
        range = {start, f.sampleAtFrame(f.frame) - f.take.scheduledStart() - start};
        f.noSignal[0] = true; f.recordUntil(f.position + 2 * Fs);
        f.checkLiveInputs(false, true, "캠1 영상 입력이 끊겼습니다.");
        start = f.sampleAtFrame(f.frame) - f.take.scheduledStart();
    }
    f.stop();
    f.checkInputLoss("캠1 영상 입력이 끊긴 구간이 있습니다.");
    require(f.placed().state == TakeState::partial && f.camera(0).gaps.size() == 3,
            "Expected two recovered outages and one missing tail");
    f.reopen();
    const auto& cam = f.camera(0);
    require(cam.gaps.size() == 3 && cam.availableRanges.size() == 3
            && cam.gaps.back().start + cam.gaps.back().length == f.placed().logicalLength,
            "Reopening must preserve all signal gaps, including the missing tail");
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        const auto& range = cam.availableRanges[i];
        require(std::abs(range.start - expected[i].start) <= 1 && std::abs(range.length - expected[i].length) <= 2,
                "Each restored picture sequence must keep its original timeline position");
    }
}

void silentSecondCamera()
{
    Recording f(2);
    f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    f.checkLiveInputs(true, true, "");
    f.noSignal[1] = true; f.recordUntil(f.position + 30 * Fs);
    f.checkLiveInputs(true, false, "캠2 영상 입력이 끊겼습니다.");
    f.stop();
    f.checkInputLoss("캠2 영상 입력이 끊긴 구간이 있습니다.");
    require(available(f.camera(0)) == f.placed().logicalLength && f.camera(1).gaps.size() == 1
            && bool(f.report["cameras"][1]["video"]["mux"]["finalized"]),
            "Cam2 input loss must keep cam1 intact and finalize cam2");
}

void bothInputsResume()
{
    Recording f(2);
    f.begin(); f.recordUntil(f.take.scheduledStart() + 3 * Fs);
    f.noSignal = {true, true}; f.recordUntil(f.position + 3 * Fs);
    f.checkLiveInputs(false, false, "두 카메라의 영상 입력이 끊겼습니다.");
    f.noSignal[0] = false; f.recordUntil(f.position + 3 * Fs);
    f.checkLiveInputs(true, false, "캠2 영상 입력이 끊겼습니다.");
    f.noSignal[1] = false; f.recordUntil(f.position + 3 * Fs);
    f.checkLiveInputs(true, true, "");
    f.stop();
    f.checkInputLoss("두 카메라의 영상 입력이 끊긴 구간이 있습니다.");
    for (unsigned i = 0; i < 2; ++i)
        require(f.camera(i).gaps.size() == 1 && f.camera(i).availableRanges.size() == 2,
                "Each camera must resume independently");
}

void rotation()
{
    Recording f(2);
    RecorderSettings settings(f.root.getChildFile("settings"));
    auto next = f.settings;
    next.cameraRotation[0] = (next.cameraRotation[0] + 90) % 360;
    check(settings.set(next)); f.session.setCameraRotation(settings.get());
    f.begin(); f.unplugSecond();
    f.recordUntil(f.position + 2 * Fs);
    f.stop();
    const auto original = f.root.getChildFile(f.camera(0).relativePath);
    const auto before = MediaIndex().openVideo(original, Fs)->rotation;
    require(before == 90 && f.placed().state == TakeState::partial && available(f.camera(0)) == f.placed().logicalLength,
            "Expected rotated original and isolated cam2 loss");
    f.reopen();
    f.session.enterTimeline(true); f.session.goToStart(); f.session.play();
    const auto plan = RecordingPlacementTestAccess::playback(f.session);
    const auto clip = std::find_if(plan.begin(), plan.end(), [](const auto& c) { return c.camera == 0; });
    require(clip != plan.end() && clip->source, "Missing cam1 from reopened timeline");
    std::cout << "  cam1 original=" << before << " timeline=" << clip->source->rotation
              << " recovery copy=" << (clip->source->file != original) << '\n';
    require(clip->source->rotation == before, "Reopened cam1 must keep the recorded orientation");
}
}

int runAudit1213T1vTests()
{
    using namespace audit1213::gocue::recorder;
    recorder_test::Suite tests;
    tests.test("audit1213 T1v-1: cam2 prefix after 24 minutes offline and retry", longDisconnect);
    tests.test("Encoder delayed 1.5 seconds with continuous camera input", delayedEncoder);
    tests.test("audit1213 T1v-2: timeline claps one hour apart", clockDrift);
    tests.test("audit1213 T1v-3: next take after positionless ASIO overload", afterOverload);
    tests.test("audit1213 T1v-4: timeline recording at 8192 frames and 48 kHz", [] { largeBuffer(0); });
    tests.test("Listening at 8192 frames with a buffer of input and output latency", [] { largeBuffer(8192); });
    tests.test("audit1213 T1v-5: connected capture board silent for 30 seconds", silentSource);
    tests.test("audit1213 T1v-5: connected capture board resumes for 10 seconds after a 30 second pause", resumedSource);
    tests.test("audit1213 T1v-5: repeated outages and a missing tail survive reopen", repeatedSignalLoss);
    tests.test("audit1213 T1v-5: cam2 silent for 30 seconds with a finalized MP4", silentSecondCamera);
    tests.test("audit1213 T1v-5: both inputs lost and restored independently", bothInputsResume);
    tests.test("30 to 60 fps recording survives a brief input pause", briefPause);
    tests.test("audit1213 T1v-6: rotated cam1 playback after partial take reopen", rotation);
    return tests.result("audit1213-t1v");
}
