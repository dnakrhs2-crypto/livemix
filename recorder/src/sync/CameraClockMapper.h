#pragma once
#include "ClockMapper.h"
#include "record/VideoCfrScheduler.h"
#include <atomic>

namespace gocue::recorder
{
enum class CameraClockSource { unavailable, deviceTimestamp, ptsArrivalEstimated };
const char* cameraClockSourceName(CameraClockSource) noexcept;
enum class CameraEpochReason
{
    none, initial, generationChange, ptsRegression, qpcRegression, timestampJump,
    timingSourceChange, explicitDiscontinuity, calibrationChange, invalidStamp
};
const char* cameraEpochReasonName(CameraEpochReason) noexcept;
struct CameraClockQuality
{
    CameraClockSource source = CameraClockSource::unavailable;
    bool warmingUp = true;
    std::uint64_t observations = 0, outliers = 0;
    double windowSeconds = 0, ppm = 0, residualRmsMs = 0;
    // Delay from the ESTIMATED timestamp reference to callback; not a physical
    // exposure measurement. In fallback, the reference is the 10th percentile.
    double arrivalDelayP10Ms = 0, arrivalDelayP50Ms = 0, arrivalDelayP95Ms = 0;
};
struct CameraClockSnapshot
{
    bool valid = false;
    std::uint64_t epoch = 0, generation = 0;
    CameraEpochReason reason = CameraEpochReason::none;
    std::int64_t qpcFrequency = 0, ptsOrigin100ns = 0, qpcOrigin = 0;
    std::int64_t firstPts100ns = 0, lastPts100ns = 0;
    std::int64_t cameraResidualLatency100ns = 0; // positive => timestamp is late
    double qpcTicksPer100ns = 0, qpcOffsetAtOrigin = 0;
    CameraClockQuality quality;
    std::optional<std::int64_t> timestampQpc(const FrameStamp&) const noexcept;
};
struct CaptureSample
{
    std::int64_t sample = 0, captureQpc = 0;
    std::uint64_t masterEpoch = 0, cameraEpoch = 0;
    ClockGrade masterGrade = ClockGrade::unavailable;
    CameraClockSource cameraSource = CameraClockSource::unavailable;
};
class CameraClockMapper
{
public:
    CameraClockMapper(const ClockMapper& master, std::int64_t qpcFrequency, Rational nativeFps,
                      std::int64_t cameraResidualLatency100ns = 0);
    // Sole camera/sync worker. FrameStamp has no discontinuity flag; the capture
    // owner must call reset() for MF discontinuity/type-change notifications that
    // are not represented by generation/PTS. All consumers must check BOTH epochs.
    bool observe(const FrameStamp&);
    // Explicit recoverable notification, on the next valid frame. A PTS-only
    // source gets a provisional callback anchor while its lower-envelope fit
    // warms again; this remains estimated timing, not an exposure measurement.
    bool reanchor(const FrameStamp&);
    void reset(CameraEpochReason = CameraEpochReason::explicitDiscontinuity);
    void setResidualLatency(std::int64_t latency100ns); // worker; new epoch
    std::optional<CameraClockSnapshot> snapshot() const noexcept { return published.read(); }
    std::optional<CaptureSample> captureSample(const FrameStamp&) const noexcept;
    std::optional<CaptureSample> captureSample(const FrameStamp&, const ClockSnapshot&) const noexcept;
    const ClockMapper& masterClock() const noexcept { return master; }
    Rational nativeRate() const noexcept { return fps; }
private:
    void beginEpoch(CameraEpochReason, const FrameStamp&);
    void fit();
    const ClockMapper& master;
    Rational fps;
    CameraClockSnapshot state;
    AtomicSnapshot<CameraClockSnapshot> published;
    FrameStamp previous;
    bool havePrevious = false;
    std::int64_t lastFitQpc = 0;
    std::vector<clock_detail::Point> window;
    std::vector<double> directDelays;
};
// Production CFR adapter. N0 (recording) or O0 (dubbing) is explicitly reserved
// after clock warmup. It is NEVER the first callback/first retained frame. The
// camera worker calls observe(stamp) before submitting that frame to this adapter;
// map() only reads snapshots, so already observed preroll can be mapped again.
// Unannounced epoch changes throw; explicit reanchors accept a new camera epoch
// in the same device generation, retaining N0 and the ASIO epoch. Negative
// preroll times remain negative; the owner retains/selects preroll before pushing
// nonnegative CfrInput into VideoCfrScheduler. now() never applies Lcam.
// While the live ASIO model is unreadable (its writer preempted mid-publication),
// published invalid or late, the newest valid model of the SAME epoch carries on
// for heldMasterSeconds past its last observation; a published epoch or rate
// change still ends the lane at once. With a reserved output origin, a change
// confined to fit observations can also be bridged on the same sample axis.
// A refit that ends or replaces the hold can map tens of ms away from the
// held model. That step is carried and
// run out at stepSlew of elapsed time, so camera times and the deadline never go back.
class CameraSampleTimeMapper final : public CameraTimeMapper
{
public:
    static constexpr double heldMasterSeconds = 10, stepSlew = 0.01;
    CameraSampleTimeMapper(CameraClockMapper&, std::int64_t originSample, std::uint32_t sampleRate,
                          std::uint64_t masterEpoch, CameraClockSnapshot preparedCamera);
    CameraSampleTimeMapper(CameraClockMapper&, std::int64_t outputOrigin, std::uint32_t sampleRate,
                          ClockSnapshot preparedOutput, CameraClockSnapshot preparedCamera);
    std::int64_t map(const FrameStamp&) override;
    std::int64_t now(std::int64_t qpc) const override;
    void reanchor() noexcept override { reanchorPending = true; }
    MasterHoldCounters masterHolds() const noexcept override;
private:
    std::optional<ClockSnapshot> liveMaster() const;
    static ClockSnapshot bridgeReach(ClockSnapshot) noexcept;
    std::optional<ClockSnapshot> heldMaster() const noexcept;
    std::optional<std::int64_t> masterSample(const std::optional<ClockSnapshot>& live, std::int64_t qpc) const;
    double stepAt(std::int64_t qpc) const noexcept;
    void noteHold(const std::optional<ClockSnapshot>& live, std::int64_t qpc) const noexcept;
    CameraClockMapper& camera;
    std::int64_t origin;
    std::uint32_t rate;
    std::uint64_t audioEpoch, videoEpoch;
    std::uint64_t generation;
    bool outputAnchored = false, reanchorPending = true, mapped = false;
    std::int64_t lastTime = 0, timeOffset = 0;
    // CFR worker only: the newest valid live model, the model the last mapping
    // used (and whether as a bridge), and the carried step (samples at stepQpc,
    // run-out per tick).
    mutable std::optional<ClockSnapshot> held, used;
    mutable bool usedBridge = false;
    mutable double step = 0, stepPerTick = 0;
    mutable std::int64_t stepQpc = 0;
    mutable std::atomic<std::uint64_t> holdsUnreadable{0}, holdsInvalid{0}, holdsStale{0};
    mutable std::atomic<std::int64_t> maxHoldLagMicroseconds{0}, maxStepMicroseconds{0};
};
// Dubbing uses one prepared ASIO/QPC model to anchor the first camera frame to
// reserved O0, then absolute MF PTS deltas. Fit epoch churn when output starts
// cannot invalidate every video frame. The owner still stops on native ASIO
// discontinuity. Explicit source notifications reanchor once; generation changes
// and unannounced invalid timestamps still terminate this lane.
class AnchoredCameraTimeMapper final : public CameraTimeMapper
{
public:
    AnchoredCameraTimeMapper(ClockSnapshot, CameraClockSnapshot, std::int64_t originSample, std::uint32_t sampleRate);
    std::int64_t map(const FrameStamp&) override;
    std::int64_t now(std::int64_t qpc) const override;
    void reanchor() noexcept override { anchored = false; reanchorPending = true; }
private:
    ClockSnapshot master;
    CameraClockSnapshot preparedCamera;
    std::int64_t origin, originQpc = 0, firstPts = 0, firstTime = 0;
    std::uint32_t rate;
    FrameStamp previous;
    bool anchored = false, reanchorPending = false, hasMappedFrame = false;
    std::int64_t lastTime = 0;
};
// Absolute rational rescale, floor rounding; never accumulate rounded periods.
std::optional<std::int64_t> nativeFrameToSample(std::int64_t frame, Rational fps, std::uint32_t sampleRate) noexcept;
std::optional<std::int64_t> sampleToTime100ns(std::int64_t sample, std::uint32_t sampleRate) noexcept;
}
