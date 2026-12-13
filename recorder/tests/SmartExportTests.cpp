#include "export/H264StreamCopy.h"
#include "export/MaterialExporter.h"
#include "record/Mp4TakeWriter.h"
#include "record/NvencEncoder.h"
#include "record/ReferenceMixWriter.h"
#include "FramePatternSource.h"
#include "TestSupport.h"
#include <algorithm>
#include <cstring>

using namespace gocue::recorder;
using recorder_test::require;

namespace
{
constexpr int takeFrames = 68, frameSamples = 1600;
std::shared_ptr<const RecordedVideoPackets> writeTake(const juce::File& file, unsigned patternId, const char* profile, bool keep = false)
{
    auto encoder = NvencEncoder::configuredContext({30, "p5"});
    ffCheck(av_opt_set(encoder->priv_data, "profile", profile, 0), "Select fixture H.264 profile");
    ffCheck(avcodec_open2(encoder.get(), encoder->codec, nullptr), "Open real NVENC take encoder");
    ReferenceMixWriter audio(48000);
    Mp4TakeWriter writer(file, *encoder, audio.context(), nullptr, {}, 90, keep);
    auto packet = ffPacket();
    const auto encode = [&](const AVFrame* frame)
    {
        ffCheck(avcodec_send_frame(encoder.get(), frame), "Encode NVENC take pattern");
        for (;;)
        {
            const int got = avcodec_receive_packet(encoder.get(), packet.get());
            if (got == AVERROR_EOF || got == AVERROR(EAGAIN)) break;
            ffCheck(got, "Receive NVENC take pattern");
            packet->duration = 1;
            writer.video(*packet);
            av_packet_unref(packet.get());
        }
    };
    VideoSurface surface; surface.prepare(1920, 1080);
    auto frame = ffFrame();
    frame->width = 1920; frame->height = 1080; frame->format = AV_PIX_FMT_NV12;
    frame->colorspace = encoder->colorspace; frame->color_range = encoder->color_range;
    frame->color_primaries = encoder->color_primaries; frame->color_trc = encoder->color_trc;
    frame->data[0] = surface.y(); frame->data[1] = surface.uv();
    frame->linesize[0] = frame->linesize[1] = 1920;
    const PacketSink audioSink = [&](const AVPacket& p) { writer.audio(p); };
    const std::vector<float> silence(frameSamples * 2);
    for (int n = 0; n < takeFrames; ++n)
    {
        probe::paintPattern(surface, {unsigned(n + 1), patternId});
        frame->pts = n; frame->duration = 1; frame->pict_type = n % 30 == 0 ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        encode(frame.get());
        audio.append(silence.data(), frameSamples, audioSink);
    }
    encode(nullptr); audio.finishInput(audioSink); writer.finalize();
    return writer.takeVideo();
}

struct ExpectedFrame { int take, source; bool copied; };
struct Fixture
{
    juce::TemporaryFile scratch;
    RecorderProject project;
    std::array<std::shared_ptr<const VideoIndex>, 2> takes;
    std::vector<ExpectedFrame> expected;
    bool differentProfile;

    explicit Fixture(bool different) : differentProfile(different)
    {
        MediaIndex index;
        auto media = std::make_shared<MediaRegistry>();
        for (int t = 0; t < 2; ++t)
        {
            MediaAsset asset; asset.originalFormat.codec = "h264"; asset.originalFormat.width = 1920; asset.originalFormat.height = 1080;
            asset.relativePath = "media/takes/" + juce::String(t + 1) + "/cam1.mp4"; asset.contentIdentity = asset.assetId;
            asset.logicalLength = takeFrames * frameSamples; asset.availableRanges = {{0, asset.logicalLength}};
            asset.sourceUnitsNumerator = 30; asset.sourceUnitsDenominator = project.Fs;
            Take take; take.number = t + 1; take.state = TakeState::complete; take.createdAt = "2026-09-09";
            take.logicalLength = asset.logicalLength; take.cam1AssetId = asset.assetId;
            media->assets.push_back(asset); media->takes.push_back(take);
            const auto path = scratch.getFile().getChildFile(asset.relativePath);
            writeTake(path, unsigned(t + 1), different && t == 1 ? "main" : "high");
            takes[t] = index.openVideo(path, project.Fs);
            require(takes[t]->idrs == std::vector<std::size_t>{0, 30, 60}, "Recorded closed GOP boundaries");
        }
        project.media = media;
        Track lane;
        // Source coordinates and expected prefix lengths are independent of the export planner.
        // The adjacent clips starting at 17 and 38 stay in one source run across the edit.
        struct Edit { int take, first, length, prefix; };
        const Edit edits[]{{0,55,12,5}, {-1,0,4,4}, {1,23,16,7}, {1,41,7,7}, {0,17,21,13}, {0,38,7,0}, {0,30,8,0}};
        for (const auto& e : edits)
        {
            if (e.take >= 0)
            {
                Clip clip; clip.trackId = lane.trackId; clip.assetId = media->assets[e.take].assetId;
                clip.timelineStartSample = Sample(expected.size()) * frameSamples;
                clip.sourceIn = e.first * frameSamples; clip.lengthSamples = e.length * frameSamples;
                lane.clips.edit().push_back(clip);
            }
            for (int i = 0; i < e.length; ++i)
                expected.push_back({e.take, e.first + i, i >= e.prefix && !(different && e.take == 1)});
        }
        project.tracks.push_back(lane);
        exportCheck(project.validate());
    }
};

std::vector<std::uint8_t> packetBytes(const VideoIndex& index, std::size_t k)
{
    const auto& p = index.packets.at(k);
    juce::FileInputStream input(index.file);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(p.bytes));
    require(input.openedOk() && input.setPosition(p.offset) && input.read(bytes.data(), p.bytes) == p.bytes, "Read exact on-disk MP4 sample");
    return bytes;
}

void checkExport(const Fixture& f, bool materials, std::optional<SampleRange> range = {})
{
    ExportJob job(f.project, f.scratch.getFile(), {}, range);
    ExportActivity gate; ExportControl control(gate);
    double fraction = 0;
    control.onProgress = [&](const ExportProgress& p)
    {
        require(p.fraction >= fraction && p.fraction <= 1, "Monotonic export progress");
        fraction = p.fraction;
    };
    if (materials) MaterialExporter::run(job, {}, control);
    else FinalVideoExporter::run(job, {}, control);
    require(fraction == 1, "Progress reaches completion");
    const auto manifest = juce::JSON::parse(job.outputDirectory.getChildFile("export-manifest.json"));
    const auto name = materials ? "cam1.mp4" : "final.mp4";
    const auto row = manifest["files"][0];
    require(row["name"].toString() == name && bool(row["verified"]), "Verified camera entry on disk");
    for (const auto* stage : {"prepare", "render", "verify", "publish"})
        require(double(row["stageSeconds"][stage]) > 0, "Measured camera stage seconds on disk");
    MediaIndex index; const auto path = job.outputDirectory.getChildFile(name);
    const auto output = index.openVideo(path, job.snapshot.Fs);
    require(output->rotation == 90 && Sample(output->packets.size()) == job.range.frameCount, "Display rotation and output frame count");
    std::array<Sample, 2> copied{}, encoded{};
    Sample black = 0, checkedPixels = 0;
    bool previousCopied = false;
    ExportVerificationObserver observer;
    observer.video = [&](Sample n, const AVFrame& decoded)
    {
        require(decoded.format == AV_PIX_FMT_NV12 && decoded.data[1], "GPU observer receives CPU NV12");
        const auto& e = f.expected.at(std::size_t(job.range.firstFrame + n));
        const auto& p = output->packets.at(std::size_t(n));
        if (!e.copied && (!n || previousCopied)) require(p.keyframe && p.idr, "First encoded packet is a real IDR");
        previousCopied = e.copied;
        if (e.take < 0)
        {
            for (int y = 0; y < decoded.height; y += 32)
                for (int x = 0; x < decoded.width; x += 32)
                    require(std::abs(int(decoded.data[0][y * decoded.linesize[0] + x]) - 16) <= 2, "Black gap pixels");
            ++black;
        }
        else
        {
            const auto id = probe::readPattern(decoded.data[0], decoded.linesize[0], decoded.width, decoded.height);
            require(id && id->camera == unsigned(e.take + 1) && id->frame == unsigned(e.source + 1), "Decoded take and source frame number");
            if (e.copied)
            {
                const auto& source = *f.takes[e.take];
                require(p.keyframe == source.packets[e.source].keyframe && packetBytes(*output, std::size_t(n)) == packetBytes(source, e.source),
                    "Copied MP4 sample equals source byte for byte with original key flag");
                ++copied[e.take];
            }
            else ++encoded[e.take];
        }
        ++checkedPixels;
    };
    FinalVideoExporter::verify(path, job.range.frameCount, job.range.sampleCount, job.snapshot.Fs, job.snapshot.fps, control, observer);
    const auto totalCopies = copied[0] + copied[1];
    require(checkedPixels == job.range.frameCount && Sample(row["copiedFrames"]) == totalCopies
        && Sample(row["encodedFrames"]) == encoded[0] + encoded[1] + black && Sample(row["blackFrames"]) == black
        && bool(row["streamCopy"]) == (totalCopies > 0), "Manifest matches decoded and copied frame counts");
    for (int t = 0; t < 2; ++t)
    {
        if (!copied[t] && !encoded[t]) continue;
        const auto* sources = row["streamCopySources"].getArray();
        require(sources != nullptr, "Per-source copy decisions");
        const auto source = std::find_if(sources->begin(), sources->end(), [&](const auto& info)
            { return info["assetId"].toString() == f.project.media->assets[t].assetId; });
        require(source != sources->end() && (*source)["streamCopy"] == juce::var(copied[t] > 0)
            && Sample((*source)["copiedFrames"]) == copied[t] && Sample((*source)["encodedFrames"]) == encoded[t],
            "Manifest counts by camera take");
        const bool incompatible = f.differentProfile && t == 1;
        require(bool((*source)["eligible"]) == !incompatible && (!incompatible || (*source)["reason"].toString().contains("SPS")),
            "Different-profile take records the SPS mismatch");
    }
}
}

int runRecordedIndexTests()
{
    recorder_test::Suite s;
    s.test("Only the exact complete mux table bypasses the MP4 scan", []
    {
        juce::TemporaryFile scratch;
        const auto file = scratch.getFile().getChildFile("cam1.mp4");
        const auto saved = writeTake(file, 1, "high", true);
        require(saved && saved->packets.size() == takeFrames, "Complete fragments did not reach playback");
        MediaIndex index;
        const auto scanned = index.openVideo(file, 48000);
        constexpr Sample length = takeFrames * frameSamples;
        const auto verify = [&](const RecordedVideoPackets& table, Sample confirmed, bool reused)
        {
            const auto opened = index.openVideo(file, 48000, &table, confirmed);
            require(opened->reusedPackets == reused, "Wrong scan/reuse path");
            require(opened->length == length && opened->rotation == 90 && opened->idrs == scanned->idrs
                && opened->packets.size() == scanned->packets.size(), "Final MP4 header or GOP mismatch");
            for (size_t i = 0; i < opened->packets.size(); ++i)
            {
                const auto& a = opened->packets[i]; const auto& b = scanned->packets[i];
                require(a.pts == b.pts && a.dts == b.dts && a.duration == b.duration && a.offset == b.offset
                    && a.bytes == b.bytes && a.keyframe == b.keyframe && a.idr == b.idr
                    && a.sample == b.sample && a.endSample == b.endSample, "Wrong recorded packet");
            }
        };
        verify(*saved, length, true);
        verify(*saved, length - 300, true);
        verify(*saved, length - frameSamples, false);
        verify(*saved, length + 1, false);
        auto bad = *saved;
        ++bad.packets[35].offset; verify(bad, length, false);
        bad = *saved; ++bad.packets[12].pts; verify(bad, length, false);
        bad = *saved; ++bad.timeBaseDen; verify(bad, length, false);
        bad = *saved; bad.packets.pop_back(); verify(bad, length, false);
        bad = *saved; ++bad.fileId; verify(bad, length, false);
    });
    return s.result("recorded-index");
}

int runSmartExportTests()
{
    recorder_test::Suite s;
    s.test("Convert four-byte AVCC lengths to Annex-B without changing payloads or confusing a non-IDR slice", []
    {
        const std::vector<std::uint8_t> avcc{0,0,0,2,9,240, 0,0,0,5,0x65,0,0,3,1};
        const std::vector<std::uint8_t> annexB{0,0,0,1,9,240, 0,0,0,1,0x65,0,0,3,1};
        auto packet = ffPacket(); ffCheck(av_new_packet(packet.get(), int(avcc.size())), "Allocate AVCC fixture");
        std::copy(avcc.begin(), avcc.end(), packet->data);
        auto original = ffPacket(); ffCheck(av_packet_ref(original.get(), packet.get()), "Keep original AVCC bytes");
        require(avccPacketToAnnexB(*packet) && std::equal(annexB.begin(), annexB.end(), packet->data)
            && std::equal(avcc.begin(), avcc.end(), original->data), "IDR and all NAL payload bytes preserved");
        original->data[10] = 0x41;
        require(!avccPacketToAnnexB(*original), "Non-IDR access unit");
        for (int size : {2, 4, 7, 14})
        {
            auto truncated = ffPacket(); ffCheck(av_new_packet(truncated.get(), size), "Allocate truncated AVCC fixture");
            std::copy_n(avcc.begin(), size, truncated->data);
            recorder_test::rejects([&] { avccPacketToAnnexB(*truncated); });
        }
    });
    s.test("Compare complete avcC and Annex-B SPS/PPS lists, NAL length size and every packet duration", []
    {
        std::uint8_t avcc[]{1,100,0,40,255,226, 0,4,0x67,100,0,40, 0,2,0x67,80, 2, 0,2,0x68,45, 0,2,0x68,46};
        std::uint8_t annexB[]{0,0,0,1,0x67,100,0,40, 0,0,1,0x67,80, 0,0,0,1,0x68,45, 0,0,1,0x68,46,0};
        AVCodecParameters source{}; source.extradata = avcc; source.extradata_size = sizeof(avcc);
        AVCodecContext encoder{}; encoder.extradata = annexB; encoder.extradata_size = sizeof(annexB); encoder.time_base = {1,30};
        VideoIndex index; index.timeBaseDen = 90000; index.packets.resize(2);
        for (auto& packet : index.packets) packet.duration = 3000;
        const auto reason = [&] { return h264CopyIncompatibility(source, encoder, index); };
        require(reason().isEmpty(), "Matching lists with mixed three/four byte start codes");
        ++avcc[15]; require(reason().contains("SPS"), "Second SPS differs"); --avcc[15];
        ++avcc[24]; require(reason().contains("PPS"), "Second PPS differs"); --avcc[24];
        --source.extradata_size; require(reason().contains("PPS"), "Truncated avcC list"); ++source.extradata_size;
        --avcc[4]; require(reason().contains("four bytes"), "Three-byte lengths cannot be rewritten in place"); ++avcc[4];
        --index.packets.back().duration; require(reason().contains("duration"), "A single short packet disqualifies the take");
    });
    s.test("Final NVENC export copies from IDRs across P-frame cuts, gaps and reordered takes", []
    {
        Fixture f(false); checkExport(f, false);
        checkExport(f, false, SampleRange{67 * frameSamples, 8 * frameSamples}); // all-copy selected range, unused encoder drain
    });
    s.test("Material camera MP4 preserves the same edited pixels and source packets", []
    {
        Fixture f(false); checkExport(f, true);
    });
    s.test("An incompatible main-profile take is fully encoded alongside a compatible high-profile take", []
    {
        Fixture f(true); checkExport(f, false);
    });
    std::cout << "SmartExportTests: " << s.passed << " passed, " << s.failed << " failed (NVIDIA D3D11VA/NVENC)\n";
    return s.failed ? 1 : 0;
}
