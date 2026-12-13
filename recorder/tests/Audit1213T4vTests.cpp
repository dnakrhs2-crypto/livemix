#include <juce_gui_extra/juce_gui_extra.h>
#include "TestSupport.h"
#include "StabilityTestAccess.h"
#include "LifecycleFixtures.h"
#include "export/WavExportWriter.h"
#include "sync/CameraClockMapper.h"
#include "ui/AudioSettingsPanel.h"
#include <windows.h>
#include <cmath>

namespace recorder_test
{
void connectAuditDevices(gocue::recorder::RecorderSession&, gocue::recorder::UserSettings&);
}
namespace gocue::recorder::exception_test
{
extern thread_local std::function<std::future<std::vector<CameraDevice>>()> cameraWorker;
}

namespace
{
using namespace gocue::recorder;
using recorder_test::require;
using Access = StabilityTestAccess;
using State = TakeController::State;
constexpr int rate = 48000, block = 1024;
constexpr Sample sec(int seconds) { return Sample(seconds) * rate; }

void check(const juce::Result& r) { require(r.wasOk(), r.getErrorMessage().toRawUTF8()); }

void pump()
{
    MSG message{};
    for (int i = 0; i < 100 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void click(juce::Button& button)
{
    require(button.isShowing() && button.isEnabled() && button.onClick, "Button unavailable");
    button.onClick();
}

// Keep private test access in this translation unit. Use the application's
// actual settings form, validation, device completion and onConfigured handler.
void attachAudio(RecorderSession&, const UserSettings&);
void completeSyntheticOpen(RecorderSession&);
AudioSettingsPanel& audioPanel(MainComponent&);
juce::ToggleButton& monoButton(AudioSettingsPanel&);
juce::ComboBox& rightOutput(AudioSettingsPanel&);
juce::String settingsMessage(MainComponent&);

template<auto Device, auto Current, auto Work, auto Panel, auto Mono, auto Right, auto Message>
struct FixtureAccess
{
    friend void attachAudio(RecorderSession& session, const UserSettings& s)
    {
        session.*Device = session.audioEngine().deviceInfo();
        session.*Current = s;
    }
    friend void completeSyntheticOpen(RecorderSession& session)
    {
        // Only a validated request gets this far. The synthetic name is
        // absent from the ASIO catalogue, so no driver can be opened.
        auto& work = session.*Work;
        auto result = work.get();
        const auto& s = result.settings;
        require(result.result.failed() && s.asioDeviceId == "synthetic-native-PCM"
                && result.result.getErrorMessage().contains(ko("선택한 ASIO 장치가 없습니다")),
                result.result.getErrorMessage().toRawUTF8());
        result.result = session.audioEngine().openSynthetic(s.preferredSampleRate, s.bufferSize, 1, 2);
        check(result.result);
        std::promise<decltype(result)> completion;
        work = completion.get_future();
        completion.set_value(std::move(result));
    }
    friend AudioSettingsPanel& audioPanel(MainComponent& main) { return *(main.*Panel); }
    friend juce::ToggleButton& monoButton(AudioSettingsPanel& panel) { return panel.*Mono; }
    friend juce::ComboBox& rightOutput(AudioSettingsPanel& panel) { return panel.*Right; }
    friend juce::String settingsMessage(MainComponent& main) { return (main.*Message)->getText(); }
};
template struct FixtureAccess<&RecorderSession::device, &RecorderSession::current, &RecorderSession::deviceWork,
    &MainComponent::audioPanel, &AudioSettingsPanel::mono, &AudioSettingsPanel::right, &MainComponent::settingsError>;

// A continuous tone makes a silent callback unambiguous. Stream a second at
// a time so even the 90-minute PCM24 case has bounded fixture memory.
void writeTone(const juce::File& file, int seconds)
{
    std::vector<float> tone(rate);
    for (int i = 0; i < rate; ++i)
        tone[i] = 0.25f * float(std::cos(juce::MathConstants<double>::twoPi * 200 * i / rate));
    WavExportWriter writer(file, rate, sec(seconds), nullptr, 2);
    for (int i = 0; i < seconds; ++i) writer.appendStereo(tone.data(), tone.data(), rate);
    writer.finish();
    writer.publish();
}

struct App
{
    juce::TemporaryFile scratch;
    const juce::File root = scratch.getFile().getChildFile("project");
    RecorderDocument doc;
    RecorderSettings settings{scratch.getFile()};
    MainComponent main;
    RecorderSession& session = Access::session(main);
    RecorderAudioEngine& audio = session.audioEngine();
    TimelineView& view = Access::timeline(main);
    std::array<float, block> input{}, left{}, right{};
    std::array<std::uint8_t, block * 3> pcm{};
    Sample position = 0;
    std::int64_t epoch = 0;
    bool peaksReady = false;

    explicit App(TakeController::VideoFactory factory = {}) : main(doc, settings, std::move(factory))
    {
        check(root.createDirectory());
        doc.newProject("T4v", rate, {30, 1});
        check(doc.saveCheckpoint(root.getChildFile("project.recorder")));
        UserSettings s;
        s.physicalInputs = {0};
        s.output.left = 0;
        s.output.right = 1;
        s.bufferSize = block;
        s.audioDefaultsApplied = true;
        check(audio.setInputMap({0, -1, -1, -1, -1, -1, -1, -1}));
        check(audio.setOutputMap(s.output));
        check(audio.openSynthetic(rate, block, 1, 2));
        check(audio.arm(0, true));
        s.asioDeviceId = audio.deviceInfo().name;
        check(settings.set(s));
        attachAudio(session, s);
        main.setSize(1526, 900);
        main.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        main.setVisible(true);
        Access::refresh(main);
    }

    RecordView& controls()
    {
        for (auto* c : main.getChildren()) if (auto* r = dynamic_cast<RecordView*>(c)) return *r;
        throw std::runtime_error("Record view missing");
    }

    // Pace the native callbacks at the device rate. Let the message thread
    // service its normal import, session and UI timers between callbacks.
    // 12/13 T4v-3 diagnosis: where this thread lost time (longest single call of each kind).
    double maxProcessMs = 0, maxPumpMs = 0, maxOutsideMs = 0;
    std::int64_t lastReturn = 0;
    static double ms(std::int64_t ticks) { return double(ticks) * 1000.0 / double(qpcFrequency()); }
    double lateMs() const { return epoch ? ms(qpcNow() - (epoch + position * qpcFrequency() / rate)) : 0.0; }
    void timedPump()
    {
        const auto started = qpcNow();
        pump();
        maxPumpMs = std::max(maxPumpMs, ms(qpcNow() - started));
    }

    bool nextBlock()
    {
        const auto entered = qpcNow();
        if (lastReturn) maxOutsideMs = std::max(maxOutsideMs, ms(entered - lastReturn));
        if (!epoch) epoch = entered;
        const auto due = epoch + position * qpcFrequency() / rate;
        while (qpcNow() < due)
        {
            timedPump();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        NativeInputView native{pcm.data(), 0, 0, nativeFormatForAsio(17)};
        const float* inputs[]{input.data()};
        float* outputs[]{left.data(), right.data()};
        BlockStamp stamp{};
        stamp.flags = samplePositionValid | latenciesValid;
        stamp.sequence = std::uint64_t(position / block);
        stamp.samplePosition = position;
        stamp.callbackQpc = due;
        stamp.sampleRate = rate;
        stamp.numSamples = block;
        const auto beforeProcess = qpcNow();
        audio.processBlock(stamp, &native, 1, inputs, outputs, 2);
        maxProcessMs = std::max(maxProcessMs, ms(qpcNow() - beforeProcess));
        position += block;
        timedPump();
        bool audible = false;
        for (int i = 0; i < block && !audible; ++i) audible = left[i] != 0 || right[i] != 0;
        lastReturn = qpcNow();
        return audible;
    }

    void importTone(int seconds)
    {
        const auto wav = scratch.getFile().getChildFile("tone.wav");
        writeTone(wav, seconds);
        // Wait for the background waveform job as well, so it cannot
        // contribute any reads to the later record-button measurement.
        session.onLoadedPeaks = [this, display = session.onLoadedPeaks](const Id& id, PeakSnapshot peaks, unsigned ch)
        {
            display(id, std::move(peaks), ch);
            peaksReady = true;
        };
        main.filesDropped({wav.getFullPathName()}, 10, 10);
        std::cout << "  importing " << seconds << " s stereo PCM24 at 48000 Hz" << std::endl;
        lifecycleFixture::until([&]
        {
            nextBlock();
            require(session.error.isEmpty(), session.error.toRawUTF8());
            return peaksReady && session.showingPlayback() && !session.busy();
        }, seconds > 60 ? 600000 : 20000);
        Access::refresh(main);
        require(doc.getProject().activeTimelineEnd() == sec(seconds) && view.isShowing()
                && doc.getProject().tracks.size() == 1 && clips().size() == 1, "Import did not create one full clip");
        require(audio.clockReady(), "Synthetic audio clock not ready");
    }

    const std::vector<Clip>& clips() const { return doc.getProject().tracks.front().clips.items(); }

    void select(int seconds)
    {
        // The enabled camera occupies the first display row even before a take exists.
        const juce::Point<float> p{std::round(Access::x(view, sec(seconds))), TimelineLayout::rowHeight + 48};
        Access::mouse(view, 0, p, p);
        Access::mouse(view, 2, p, p);
        require(doc.getSelection().size() == 1 && doc.getSelection().front() == clips().back().clipId,
                "Clip body click did not select the intended clip");
    }

    void seek(int seconds)
    {
        auto* ruler = view.findChildWithID("timelineRuler");
        require(ruler && ruler->isShowing(), "Timeline ruler unavailable");
        const juce::Point<float> p{std::round(Access::x(view, sec(seconds))), 15};
        const auto now = juce::Time::getCurrentTime();
        const auto event = [&](int mods)
        {
            return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), p, juce::ModifierKeys(mods),
                                    1, 0, 0, 0, 0, ruler, ruler, now, p, now, 1, false);
        };
        ruler->mouseDown(event(juce::ModifierKeys::leftButtonModifier));
        ruler->mouseUp(event(0));
        for (int i = 0; i < 10; ++i) nextBlock();
        require(view.edits.playhead() == sec(seconds), "Ruler did not seek to the requested second");
    }

    void playFrom(int seconds)
    {
        seek(seconds);
        // 12/13: full runs failed here three times, never alone. The block clock starts at the first block
        // of the test, so time spent on import and seek made this thread pull ~60 blocks back to back after
        // Play (late at Play 1500 ms; afterwards processBlock <0.1 ms, pump <8 ms) and the playback reader
        // fell behind that burst. A device never makes up earlier time in a burst: report it and re-base.
        std::cout << "  before Play: " << lateMs() << " ms behind the block clock; longest pump " << maxPumpMs
                  << " ms, processBlock " << maxProcessMs << " ms, gap outside nextBlock " << maxOutsideMs << " ms\n";
        epoch = qpcNow() - position * qpcFrequency() / rate;
        const auto lateAtPlay = lateMs();
        maxProcessMs = maxPumpMs = maxOutsideMs = 0;
        click(view.transport.play);
        lifecycleFixture::until([&] { return nextBlock(); });
        const auto lateAtSound = lateMs();
        double behindMs = 0;
        for (int i = 0; i < rate / block; ++i)
        {
            behindMs = std::max(behindMs, lateMs());
            if (nextBlock()) continue;
            std::cout << "  silent block " << i << "/" << rate / block << ", test thread up to " << behindMs
                      << " ms behind its block clock (late at Play " << lateAtPlay << " ms, at first sound "
                      << lateAtSound << " ms; since Play the longest processBlock " << maxProcessMs
                      << " ms, pump " << maxPumpMs << " ms, gap outside nextBlock " << maxOutsideMs << " ms)\n";
            require(false, "Missing audio before edit");
        }
        require(session.playing() && session.showingPlayback(), "Playback not running before edit");
    }
};

std::uint64_t readBytes()
{
    IO_COUNTERS io{};
    require(GetProcessIoCounters(GetCurrentProcess(), &io) != 0, "Cannot measure process reads");
    return io.ReadTransferCount;
}

struct Preparation
{
    std::uint64_t bytes = 0;
    std::int64_t pressed = 0, videoBegin = 0;
    std::atomic<std::int64_t> firstFrame{0};
    std::atomic<unsigned> frames{0};
    bool checked = false, ready = false;
};

// The CPU encoder fixture normally reports ready immediately. Use the same
// PTS-only clock and readiness conditions as LiveTakeVideo for this test.
class ClockedCamera final : public ITakeVideoStream
{
public:
    ClockedCamera(lifecycleFixture::Faults& faults, Preparation& measurement)
        : camera(faults), timing(measurement) {}
    void configureClock(const ClockMapper& master, Sample latency) override
    {
        clock = std::make_unique<CameraClockMapper>(master, qpcFrequency(), Rational{30, 1}, latency);
    }
    void prepare(const juce::File& path, NvencProfile profile, Rational fps, const AVCodecContext& aac) override
    {
        camera.prepare(path, profile, fps, aac);
    }
    void offer(const VideoSurface& f) noexcept override
    {
        if (!timing.frames++) timing.firstFrame = qpcNow();
        clock->observe(f.stamp);
        camera.offer(f);
    }
    bool ready() const noexcept override
    {
        const auto video = clock->snapshot();
        const auto master = clock->masterClock().snapshot();
        timing.checked = true;
        timing.ready = video && video->valid && master && master->valid;
        return timing.ready;
    }
    void startAt(ClockMapping m, Sample at, unsigned fs, std::function<Sample()> length) override
    { camera.startAt(m, at, fs, std::move(length)); }
    void audioPacket(const AVPacket& p) override { camera.audioPacket(p); }
    void sourceFailed(Sample at) noexcept override { camera.sourceFailed(at); }
    void endAt(Sample at) noexcept override { camera.endAt(at); }
    void audioDone() noexcept override { camera.audioDone(); }
    void finish() override { camera.finish(); }
    bool failed() const noexcept override { return camera.failed(); }
    Sample availableSamples() const noexcept override { return camera.availableSamples(); }
    bool thumbnailReady() const noexcept override { return camera.thumbnailReady(); }
    juce::var report() const override { return camera.report(); }
private:
    lifecycleFixture::Camera camera;
    Preparation& timing;
    std::unique_ptr<CameraClockMapper> clock;
};

// The preview source is already running before Record. Feed the controller
// continuously, including while the listening audio is being opened.
struct CameraFeed
{
    CameraClockMapper preview;
    std::atomic<bool> stop{false};
    std::thread worker;
    explicit CameraFeed(RecorderSession& session)
        : preview(session.audioEngine().masterClock(), qpcFrequency(), {30, 1}),
          worker([this, &session]
          {
              VideoSurface frame;
              frame.prepare(1920, 1080);
              const auto start = std::chrono::steady_clock::now();
              const auto epoch = qpcNow();
              for (std::int64_t i = 0; !stop; ++i)
              {
                  std::this_thread::sleep_until(start + std::chrono::nanoseconds(i * 1000000000 / 30));
                  frame.stamp.frame = i + 1;
                  frame.stamp.generation = 1;
                  frame.stamp.pts100ns = i * 10000000 / 30;
                  frame.stamp.callback = epoch + i * qpcFrequency() / 30;
                  preview.observe(frame.stamp);
                  session.takeController().offer(0, frame);
              }
          }) {}
    ~CameraFeed() { stop = true; worker.join(); }
};

void recordLongImport()
{
    lifecycleFixture::Faults faults;
    std::array<Preparation, 2> measurements{};
    unsigned attempt = 0;
    App app([&]
    {
        // TakeController requests the video stream immediately after preparing
        // listening audio, before installing the sink that receives frames.
        auto& m = measurements.at(attempt);
        m.videoBegin = qpcNow();
        m.bytes = readBytes() - m.bytes;
        return std::make_unique<ClockedCamera>(faults, m);
    });
    app.importTone(90 * 60);
    const auto original = app.root.getChildFile(app.doc.getProject().media->assets.front().relativePath);
    const auto caches = app.root.getChildFile("cache/imported-audio").findChildFiles(juce::File::findFiles, true, "audio.wav");
    require(original.getSize() >= sec(5400) * 6 && caches.size() == 1 && caches[0].getSize() >= sec(5400) * 8,
            "Expected a prepared 90-minute stereo original and PCM cache");
    const auto total = std::uint64_t(original.getSize() + caches[0].getSize());
    std::cout << "  ready: original=" << original.getSize() << ", cache=" << caches[0].getSize()
              << ", combined bytes=" << total << std::endl;

    auto s = app.settings.get();
    recorder_test::connectAuditDevices(app.session, s);
    check(app.settings.set(s));
    CameraFeed feed(app.session);
    auto& take = app.session.takeController();
    bool startedBoth = true, reused = true;
    for (; attempt < measurements.size(); ++attempt)
    {
        lifecycleFixture::until([&]
        {
            app.nextBlock();
            const auto clock = feed.preview.snapshot();
            return clock && clock->valid && app.session.readyToRecord() && app.controls().startButton.isEnabled();
        });
        app.seek(2);
        auto& m = measurements[attempt];
        m.bytes = readBytes();
        m.pressed = qpcNow();
        click(app.controls().startButton);
        require(take.state() == State::preparing && take.placementSample() == sec(2), "Record did not start at 2 s");
        lifecycleFixture::until([&]
        {
            app.nextBlock();
            return take.state() == State::recording || take.state() == State::partialFailure;
        }, 180000);
        const bool started = take.state() == State::recording;
        if (started)
        {
            lifecycleFixture::until([&] { app.nextBlock(); return app.session.elapsed() >= sec(2); });
            click(app.controls().stopButton);
            lifecycleFixture::until([&] { app.nextBlock(); return !app.session.busy(); }, 60000);
        }
        const auto report = take.report();
        const auto ms = [&](std::int64_t qpc) { return qpc ? (qpc - m.pressed) * 1000.0 / qpcFrequency() : -1.0; };
        std::cout << "  Record #" << attempt + 1 << ": bytes read before video=" << m.bytes
                  << ", video begin ms=" << ms(m.videoBegin) << ", first accepted frame ms=" << ms(m.firstFrame)
                  << ", preparation ms=" << double(report["prepareWorkMs"]) << ", armed ms=" << double(report["pressToArmedMs"])
                  << ", camera clock ready=" << m.ready << ", audio clock ready=" << app.audio.clockReady()
                  << ", started=" << started << ", length=" << take.logicalLength()
                  << ", status=" << take.statusText() << " " << take.error() << std::endl;
        require(m.videoBegin && m.checked && report.hasProperty("timelineListening") && app.audio.clockReady(),
                "Expected timeline listening and a camera clock check with a stable audio device");
        startedBoth &= started;
        reused &= m.bytes < total;
    }
    require(startedBoth, "Both Record requests must reach recording with a healthy camera and audio clock");
    require(reused, "A prepared unchanged import must not require another full source and PCM read on Record");
}

void splitPlaying()
{
    App app;
    app.importTone(12);
    app.select(3);
    app.playFrom(2);
    const auto at = app.view.edits.playhead();
    Access::key(app.view, 'S');
    const bool retained = app.session.showingPlayback();
    const auto& clips = app.clips();
    require(clips.size() == 2 && clips[0].timelineEnd() == at && clips[1].timelineStartSample == at
            && clips[0].assetId == clips[1].assetId && clips[0].sourceIn + clips[0].lengthSamples == clips[1].sourceIn
            && clips[1].timelineEnd() == sec(12), "S must split a continuous source at the playing cursor");
    int silent = 0;
    for (int i = 0; i < rate / block; ++i) if (!app.nextBlock()) ++silent;
    std::cout << "  S at " << at << " samples, playback retained=" << retained << ", silent blocks=" << silent
              << " x " << block << " (" << silent * block * 1000.0 / rate << " ms), now="
              << app.session.playhead() << ", playing=" << app.session.playing() << std::endl;
    require(app.session.error.isEmpty(), app.session.error.toRawUTF8());
    require(!silent && app.session.playing(), "A continuous split must not interrupt the audio output");
}

void deletePlaying()
{
    App app;
    app.importTone(12);
    app.select(3);
    app.seek(6);
    Access::key(app.view, 'S');
    lifecycleFixture::until([&] { app.nextBlock(); return app.session.showingPlayback() && !app.session.busy(); });
    require(app.clips().size() == 2 && app.clips()[0].timelineEnd() == sec(6)
            && app.clips()[1].timelineStartSample == sec(6), "Need exactly two adjoining clips");
    app.select(9);
    app.playFrom(8);
    const auto before = app.session.playhead();
    require(before > sec(6) && before < sec(12) && app.view.edits.enabled(TimelineAction::remove),
            "Delete must be available while playing the second clip");
    Access::button(app.view, TimelineAction::remove);
    require(app.clips().size() == 1 && app.doc.getProject().activeTimelineEnd() == sec(6), "Wrong clip deleted");
    Sample frozen = 0;
    int audible = 0;
    for (int i = 0; i < 3 * rate / block; ++i)
    {
        const bool sound = app.nextBlock();
        if (i == rate / block) frozen = app.session.playhead();
        if (i > rate / block && sound) ++audible;
    }
    const bool playing = app.session.playing(), enabled = app.view.transport.play.isEnabled();
    const auto after = app.session.playhead();
    std::cout << "  Delete at " << before << ", end=" << sec(6) << ", cursor after 1 s and 3 s=" << frozen << "/" << after
              << ", audible blocks=" << audible << ", playing=" << playing << ", Play enabled=" << enabled << std::endl;
    require(!app.session.busy() && app.session.error.isEmpty() && app.view.edits.enabled(TimelineAction::undo),
            "Undo unavailable after deletion settled");
    Access::button(app.view, TimelineAction::undo);
    require(app.clips().size() == 2 && app.doc.getProject().activeTimelineEnd() == sec(12), "Undo failed to restore clip");
    int resumed = 0;
    for (int i = 0; i < rate / block; ++i) if (app.nextBlock()) ++resumed;
    std::cout << "  Undo alone: audible blocks=" << resumed << ", cursor=" << app.session.playhead()
              << ", playing=" << app.session.playing() << std::endl;
    require(!playing && enabled && frozen == after && !audible && !resumed && !app.session.playing(),
            "Deleting past the new end must stop playback and Undo must keep it stopped");
}

void stereoReturn()
{
    struct EmptyCameraList
    {
        EmptyCameraList()
        {
            exception_test::cameraWorker = []
            {
                std::promise<std::vector<CameraDevice>> p;
                p.set_value({});
                return p.get_future();
            };
        }
        ~EmptyCameraList() { exception_test::cameraWorker = {}; }
    } empty;
    App app;
    require(!RecorderAudioEngine::deviceNames().contains(app.settings.get().asioDeviceId), "Synthetic name collision");
    click(app.controls().settingsButton);
    auto& panel = audioPanel(app.main);
    auto& mono = monoButton(panel);
    auto& right = rightOutput(panel);
    require(mono.isShowing() && !mono.getToggleState() && right.isEnabled() && right.getSelectedId() == 3,
            "Need initial stereo channels 1 and 2");
    const auto toggle = [&]
    {
        require(mono.isEnabled(), "Mono toggle disabled");
        mono.setToggleState(!mono.getToggleState(), juce::sendNotificationSync);
        if (app.session.configuring()) completeSyntheticOpen(app.session);
        lifecycleFixture::until([&] { pump(); return !app.session.configuring(); });
        std::cout << "  mono=" << mono.getToggleState() << ", right=" << right.getText()
                  << ", right enabled=" << right.isEnabled() << ", " << settingsMessage(app.main) << std::endl;
    };
    toggle();
    require(app.settings.get().output.mono && mono.getToggleState() && !right.isEnabled()
            && app.session.error.isEmpty(), "Mono did not finish applying");
    toggle();
    const auto output = app.settings.get().output;
    require(!output.mono && output.left >= 0 && output.right >= 0 && output.left != output.right
            && !mono.getToggleState() && right.isEnabled() && right.getSelectedId() == output.right + 2,
            "Turning mono off must restore a valid stereo pair");
}
}

int runAudit1213T4vTests()
{
    juce::ScopedJuceInitialiser_GUI gui;
    recorder_test::Suite suite;
    suite.test("audit1213 T4v-3: S during music playback", splitPlaying);
    suite.test("audit1213 T4v-4: Delete playing last clip then Undo", deletePlaying);
    suite.test("audit1213 T4v-5: mono on then off", stereoReturn);
    suite.test("audit1213 T4v-1: Record twice after 90-minute WAV import", recordLongImport);
    return suite.result("audit1213-t4v");
}
