#pragma once
#include "audio/RecorderAudioEngine.h"
#include "app/RecorderDocument.h"
#include "NvencEncoder.h"
#include "VideoCfrScheduler.h"
#include "sync/CalibrationProfile.h"
#include <functional>

namespace gocue::recorder
{
class ClockMapper;
struct RecordedVideoPackets;
struct TakeVideoQueues
{
    unsigned surfaces = 0, surfaceHighWater = 0, surfaceCapacity = 0;
    std::uint64_t videoPackets = 0, audioPackets = 0, videoBytes = 0, surfaceOverflow = 0;
};
// One camera stream seam. The production implementation owns independent encode
// and mux workers. Tests can inject a bounded lifecycle double without a GPU.
class ITakeVideoStream
{
public:
    virtual ~ITakeVideoStream() = default;
    virtual void prepare(const juce::File& finalFile, NvencProfile, Rational nativeRate, const AVCodecContext& audio) = 0;
    virtual void startAt(ClockMapping, std::int64_t N0, unsigned Fs, std::function<std::int64_t()> acceptedLength) = 0;
    virtual void offer(const VideoSurface&) noexcept = 0;
    virtual void audioPacket(const AVPacket&) = 0; // AAC worker, retain a packet ref if queued
    virtual bool ready() const noexcept = 0;
    virtual void sourceFailed(std::int64_t relativeSample) noexcept = 0;
    virtual void endAt(std::int64_t logicalLength) noexcept = 0;
    virtual void audioDone() noexcept = 0;
    virtual void finish() = 0; // finalization worker only
    virtual bool failed() const noexcept = 0;
    virtual bool signalLost() const noexcept { return false; } // temporary, clears on the next valid image
    virtual std::int64_t availableSamples() const noexcept = 0;
    // After finish(), return true if signal outages removed any of the durable video prefix.
    virtual bool applyCaptureGaps(MediaAsset&) const { return false; }
    virtual bool thumbnailReady() const noexcept = 0;
    virtual juce::var report() const = 0; // after finish
    virtual std::shared_ptr<const RecordedVideoPackets> recordedVideo() const { return {}; }
    virtual TakeVideoQueues queues() const noexcept { return {}; }
    // Preparation worker, before prepare/start. The audio owner outlives the stream.
    virtual void configureClock(const ClockMapper&, std::int64_t /* Lcam100ns */) {}
    // Decode producer: request a clock reanchor at the next offered frame.
    // Device removal/generation changes and persistent failures use sourceFailed.
    virtual void discontinuity() noexcept {}
    virtual bool storageFailed() const noexcept { return false; }
    virtual bool processingDelayed() const noexcept { return false; }
};

class TakeController
{
public:
    enum class State { idle, preparing, armed, recording, stopping, finalizing, done, partialFailure };
    struct Config
    {
        struct Camera2
        {
            bool enabled = false, synthetic = false;
            std::string symbolicLink;
            CameraMode mode;
            std::uint64_t generation = 0;
            std::shared_ptr<CaptureTelemetry> telemetry; // optional external capture notifications
        };
        juce::File projectDirectory;
        juce::Uuid takeId;
        Sample placementSample = 0; // reserved timeline position, independent of the capture clock
        std::function<void(EditState&)> editPlacement; // owner-thread metadata, in the same undo/journal transaction
        // Empty keeps the original normal-take path. Called on the preparation
        // worker with a frozen timeline; this provider feeds ASIO only, never WAV/AAC.
        std::function<std::unique_ptr<IPlaybackBlockProvider>()> listeningAudio;
        std::string cameraSymbolicLink;
        CameraMode cameraMode;
        bool synthetic = false;
        int projectFps = 60;
        bool externalCapture = false; // app keeps its warmed live capture across takes/tabs
        std::uint64_t cameraGeneration = 0;
        std::shared_ptr<CaptureTelemetry> cameraTelemetry; // optional external capture notifications
        Camera2 camera2; // immutable for this take; disabled/missing means no asset or stream
        std::array<int, 2> cameraRotation{}; // clockwise 0/90/180/270, frozen into each camera's MP4 at prepare
        std::array<std::optional<CalibrationProfile>, 2> calibration;
        std::array<std::string, 2> exposure{"uncontrolled", "uncontrolled"};
        std::vector<int> outputMapping; // ordered physical outputs, from the device configuration
        FileIoFaultAdapter* faults = nullptr; // worker I/O injection, never a callback
    };
    struct PlacementMetadata
    {
        bool ready = false, peaksComplete = false;
        std::int64_t N0 = -1, Nstop = -1, timelineSample = 0;
        unsigned sampleRate = 0;
        std::array<float, 8> peaks{};
        juce::File firstThumbnail;
        std::shared_ptr<PeakCache> waveform;
    };
    using VideoFactory = std::function<std::unique_ptr<ITakeVideoStream>()>;
    TakeController(RecorderDocument&, RecorderAudioEngine&, VideoFactory = {});
    ~TakeController();
    // Owner/message thread commands; slow work is deferred to workers. tick must
    // run regularly (e.g. 5-10ms during stop) on this same document owner thread.
    juce::Result prepare(Config);
    juce::Result start(std::int64_t N0 = -1); // with listening audio N0 is the audible output origin
    juce::Result stop(std::int64_t Nstop = -1);
    juce::Result reset(); // owner, completed take only; releases metadata before changing projects
    void tick();
    State state() const noexcept;
    bool structureEditingLocked() const noexcept;
    juce::String statusText() const;
    struct Warning
    {
        juce::String text;
        bool liveInputLoss = false;
    };
    Warning warningInfo() const;
    juce::String warning() const { return warningInfo().text; }
    juce::String error() const;
    bool inputLossOnly() const noexcept;
    std::int64_t scheduledStart() const noexcept;
    std::int64_t startLeadSamples() const; // default N0 distance from the current sample (startLeadFor with this take's measured durable write); after prepare
    static std::int64_t startLeadFor(unsigned sampleRate, unsigned bufferFrames, double durableWriteMs) noexcept; // max(2 buffers, clamp(4 x write, 100 ms, 250 ms))
    std::int64_t logicalLength() const noexcept;
    std::int64_t placementSample() const noexcept;
    // Owner-thread cache is populated with placeTake, without scanning media.
    // Peaks contain the converted prefix until peaksComplete after worker drain.
    const PlacementMetadata& placementMetadata() const noexcept;
    // Decode producer (or synthetic probe) only; callback never holds preview refs.
    void offer(const VideoSurface&) noexcept;
    void offer(unsigned camera, const VideoSurface&) noexcept;
    void cameraFailed(unsigned camera = 0, std::uint64_t generation = 0) noexcept;
    void cameraDiscontinuity(unsigned camera, std::uint64_t generation = 0) noexcept;
    std::shared_ptr<VideoSurfacePool> previewPool(unsigned camera = 0) const;
    bool cameraActive(unsigned) const noexcept;
    bool cameraRecording(unsigned) const noexcept;
    bool cameraDisconnected(unsigned) const noexcept;
    TakeVideoQueues cameraQueues(unsigned) const noexcept;
    juce::var report() const; // done/partialFailure only
    std::shared_ptr<const RecordedVideoPackets> recordedVideo(unsigned camera) const; // owner, completed take only
    static std::int64_t frameCount(std::int64_t samples, unsigned Fs, FrameRate fps);
    static const char* stateName(State) noexcept;
    void requestShutdown(); // owner, idempotent; tick continues durable finalization
    bool shutdownComplete() const noexcept;
    std::uint64_t generation() const noexcept;
    bool processingDelayed() const noexcept;
    // Reuse the production CFR/NVENC/MP4 workers with an explicitly reserved
    // dubbing clock. The normal take path keeps its original mapper/signatures.
    static std::unique_ptr<ITakeVideoStream> createVideoStream(std::unique_ptr<CameraTimeMapper>,
                                                            const juce::String& cameraName);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
