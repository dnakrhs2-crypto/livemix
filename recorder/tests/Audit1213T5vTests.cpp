#include <juce_gui_extra/juce_gui_extra.h>
#include "TestSupport.h"
#include "AudioRenderFixtures.h"
#include "StabilityTestAccess.h"
#include "LifecycleFixtures.h"
#include "FramePatternSource.h"
#include "ui/CameraSettingsPanel.h"
#include "ui/ExportDialog.h"
#include "ui/TrackHeader.h"
#include <windows.h>
#include <cmath>

namespace recorder_test
{
void connectAuditDevices(gocue::recorder::RecorderSession&, gocue::recorder::UserSettings&);
void releaseAuditPreview(gocue::recorder::RecorderSession&, unsigned);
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
constexpr int rate = 48000, block = 480;

void check(const juce::Result& r) { require(r.wasOk(), r.getErrorMessage().toRawUTF8()); }

// Keep the application's timers running through asynchronous capture, edits,
// preview and export. In particular, do not refresh the export form by hand.
template<class F> void until(F condition)
{
    lifecycleFixture::until([&]
    {
        MSG m{};
        for (int i = 0; i < 100 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); ++i)
        {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        return condition();
    }, 60000);
}

template<class T, class Predicate> T& child(juce::Component& parent, Predicate matches)
{
    for (auto* c : parent.getChildren())
        if (auto* item = dynamic_cast<T*>(c); item && matches(*item)) return *item;
    throw std::runtime_error("Missing UI control");
}

juce::TextButton& button(juce::Component& parent, const char* name)
{
    return child<juce::TextButton>(parent, [=](auto& b) { return b.getButtonText() == ko(name); });
}

void click(juce::Button& b)
{
    require(b.isShowing() && b.isEnabled() && b.onClick, ("Unavailable button: " + b.getButtonText()).toRawUTF8());
    b.onClick();
}

// Reuse the synthetic live slot from the timeline audit. Both inputs have
// the same 1080p mode. The pattern sources below supply their distinct pixels.
void attachSecond(RecorderSession&, UserSettings&);
void completeDeviceOpen(RecorderSession&);
juce::Component& settingsForm(MainComponent&);
CameraSettingsPanel& cameraPanel(MainComponent&);
ExportDialog& dialogOf(MainComponent&);
ExportController& controllerOf(ExportDialog&);
juce::ComboBox& videoChoice(ExportDialog&);
juce::TextButton& listenButton(ExportDialog&);

template<auto Slots, auto Work, auto Settings, auto Camera, auto Dialog, auto Controller, auto Video, auto Listen>
struct FixtureAccess
{
    friend void attachSecond(RecorderSession& session, UserSettings& s)
    {
        auto& slots = session.*Slots;
        require(slots[0] && !slots[1] && s.cameraEnabled[1] && s.cameraDeviceIds[1] == "synthetic-cam2",
                "Expected one live camera and a second synthetic selection");
        // The shared fixture creates its live slot at index zero.
        slots[1].swap(slots[0]);
        // The moved live slot still presents into cam1's window. Release that preview so the session
        // presents each slot into its own window, as after a real camera reconnect.
        recorder_test::releaseAuditPreview(session, 1);
        recorder_test::connectAuditDevices(session, s);
        require(session.cameraReady(0) && session.cameraReady(1), "Missing synthetic camera");
    }
    friend void completeDeviceOpen(RecorderSession& session)
    {
        // A camera-only Apply leaves the running ASIO engine and its clock as they were (12/13 TU fix),
        // so there is no audio open result to replace. The dialog and session own validation,
        // application and persistence.
        auto& work = session.*Work;
        require(work.valid(), "Settings did not submit the device change");
        auto result = work.get();
        const auto& s = result.settings;
        const auto failure = "A camera-only Apply must keep the running audio device: " + result.result.getErrorMessage();
        require(s.cameraEnabled[1] && s.asioDeviceId == "synthetic-native-PCM" && !result.result.failed(), failure.toRawUTF8());
        std::promise<decltype(result)> done;
        work = done.get_future();
        done.set_value(std::move(result));
    }
    friend juce::Component& settingsForm(MainComponent& m) { return *(m.*Settings)->getContentComponent(); }
    friend CameraSettingsPanel& cameraPanel(MainComponent& m) { return *(m.*Camera); }
    friend ExportDialog& dialogOf(MainComponent& m) { return *(m.*Dialog); }
    friend ExportController& controllerOf(ExportDialog& d) { return d.*Controller; }
    friend juce::ComboBox& videoChoice(ExportDialog& d) { return d.*Video; }
    friend juce::TextButton& listenButton(ExportDialog& d) { return d.*Listen; }
};
template struct FixtureAccess<&RecorderSession::cameras, &RecorderSession::deviceWork, &MainComponent::settingsWindow,
    &MainComponent::cameraPanel, &MainComponent::exportDialog, &ExportDialog::controller,
    &ExportDialog::videoChoice, &ExportDialog::listen>;

// Continuous native PCM24 input and a counter at the physical output boundary.
struct AudioFeed
{
    std::atomic<bool> stopping{false};
    std::atomic<unsigned> blocks{0}, audible{0};
    std::thread worker;
    explicit AudioFeed(RecorderAudioEngine& audio) : worker([this, &audio]
    {
        std::array<std::uint8_t, block * 3> pcm{};
        std::array<float, block> input{}, left{}, right{};
        NativeInputView native{pcm.data(), 0, 0, nativeFormatForAsio(17)};
        const float* inputs[]{input.data()};
        float* outputs[]{left.data(), right.data()};
        const auto epoch = qpcNow();
        const auto start = std::chrono::steady_clock::now();
        for (Sample at = 0; !stopping; at += block)
        {
            std::this_thread::sleep_until(start + std::chrono::microseconds(at * 1000000 / rate));
            for (int i = 0; i < block; ++i)
            {
                const auto value = crashFixture::pcm(at + i, 0) / 4;
                WavTrackWriter::packPcm24(value, pcm.data() + 3 * i);
                input[i] = float(value) / 8388608.0f;
            }
            BlockStamp stamp{};
            stamp.flags = samplePositionValid | latenciesValid;
            stamp.sequence = std::uint64_t(at / block);
            stamp.samplePosition = at;
            stamp.callbackQpc = epoch + at * qpcFrequency() / rate;
            stamp.sampleRate = rate;
            stamp.numSamples = block;
            audio.processBlock(stamp, &native, 1, inputs, outputs, 2);
            for (int i = 0; i < block; ++i)
                if (std::abs(left[i]) > .001f || std::abs(right[i]) > .001f) { ++audible; break; }
            ++blocks;
        }
    }) {}
    ~AudioFeed() { stopping = true; worker.join(); }
};

struct CameraFeed
{
    VideoSurfacePool pool{1920, 1080};
    std::atomic<std::int64_t> origin{0};
    std::shared_ptr<CaptureTelemetry> stats;
    probe::FramePatternSource source;
    CameraFeed(TakeController& take, unsigned slot)
        : stats(std::make_shared<CaptureTelemetry>(Rational{30, 1}, slot ? "cam2" : "cam1")),
          source({slot + 1, 30, 60, CaptureSubtype::nv12}, pool, stats,
                 [&take, slot](const VideoSurface& f) { take.offer(slot, f); })
    {
        std::promise<void> go;
        source.start(go.get_future().share(), origin);
        origin = qpcNow();
        go.set_value();
    }
};

struct App
{
    juce::TemporaryFile scratch;
    const juce::File root = scratch.getFile();
    RecorderDocument doc;
    RecorderSettings settings{root};
    MainComponent main{doc, settings};
    RecorderSession& session = Access::session(main);
    RecorderAudioEngine& audio = session.audioEngine();
    TakeController& take = session.takeController();
    TimelineView& view = Access::timeline(main);
    RecordView& controls = child<RecordView>(main, [](auto&) { return true; });
    ExportDialog& dialog = dialogOf(main);
    ExportController& controller = controllerOf(dialog);
    std::unique_ptr<AudioFeed> feed;

    explicit App(bool dual = false)
    {
        check(root.createDirectory());
        doc.newProject("T5v", rate, {30, 1});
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
        recorder_test::connectAuditDevices(session, s);
        // A remembered cam2 can be enabled with the checkbox alone.
        s.cameraDeviceIds[1] = "synthetic-cam2";
        s.cameraModes[1] = s.cameraModes[0];
        s.cameraEnabled[1] = dual;
        if (dual) attachSecond(session, s);
        check(settings.set(s));
        main.setSize(1526, 980);
        main.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        main.setVisible(true);
        feed = std::make_unique<AudioFeed>(audio);
    }

    void waitBlocks(unsigned count)
    {
        const auto target = feed->blocks.load() + count;
        until([&] { return feed->blocks >= target; });
    }

    void enableCam2()
    {
        require(!settings.get().cameraEnabled[1] && !session.cameraReady(1), "Cam2 already enabled");
        const auto mode = CameraMode::parse(settings.get().cameraModes[0].toStdString());
        exception_test::cameraWorker = [mode]
        {
            std::promise<std::vector<CameraDevice>> p;
            p.set_value({{"1", "Camera 1", "synthetic-cam1", {}, {mode}},
                         {"2", "Camera 2", "synthetic-cam2", {}, {mode}}});
            return p.get_future();
        };
        click(controls.settingsButton);
        exception_test::cameraWorker = {};
        auto& form = settingsForm(main);
        auto& tabs = child<juce::TabbedComponent>(form, [](auto&) { return true; });
        tabs.setCurrentTabIndex(1);
        auto& panel = cameraPanel(main);
        until([&] { return panel.isShowing() && !panel.scanning(); });
        auto& toggle = child<juce::ToggleButton>(panel, [](auto& b) { return b.getButtonText() == ko("캠2 사용"); });
        require(toggle.isEnabled() && !toggle.getToggleState(), "Cam2 toggle unavailable");
        toggle.setToggleState(true, juce::sendNotificationSync);
        auto selected = panel.read(settings.get());
        require(!RecorderAudioEngine::deviceNames().contains(selected.asioDeviceId), "Synthetic name collision");
        // Present both selected synthetic cameras as connected before Apply,
        // so the session keeps them and never opens physical capture devices.
        // Keep feeding audio through Apply, as an ASIO driver keeps calling back: a gap here
        // would be a real clock discontinuity that the engine must report.
        attachSecond(session, selected);
        click(button(form, "적용"));
        completeDeviceOpen(session);
        until([&] { return !session.configuring(); });
        require(settings.get().cameraEnabled[1] && session.cameraReady(1), "Cam2 setting was not applied");
        click(button(form, "닫기"));
    }

    void record(int seconds = 2)
    {
        require(!view.isShowing(), "Expected recording tab");
        const auto count = doc.getProject().media->takes.size();
        CameraFeed cam1(take, 0);
        std::unique_ptr<CameraFeed> cam2;
        if (settings.get().cameraEnabled[1]) cam2 = std::make_unique<CameraFeed>(take, 1);
        try
        {
            until([&] { return cam1.stats->decoded && (!cam2 || cam2->stats->decoded)
                               && session.readyToRecord() && controls.startButton.isEnabled(); });
        }
        catch (const std::exception&)
        {
            std::cout << "  record not ready: cam1 decoded=" << cam1.stats->decoded.load() << ", cam2="
                      << (cam2 ? int(cam2->stats->decoded.load()) : -1) << ", readyToRecord=" << session.readyToRecord()
                      << ", start enabled=" << controls.startButton.isEnabled() << ", cam ready=" << session.cameraReady(0)
                      << "/" << session.cameraReady(1) << ", audio clock=" << session.audioEngine().clockReady()
                      << ", reopen=" << session.audioEngine().requiresDeviceReopen() << ", error=" << session.error << std::endl;
            throw;
        }
        click(controls.startButton);
        require(take.state() == State::preparing, "Record button did not start preparation");
        until([&]
        {
            require(take.state() != State::partialFailure, take.error().toRawUTF8());
            return take.state() == State::recording && session.elapsed() >= rate * seconds;
        });
        click(controls.stopButton);
        until([&]
        {
            require(take.state() != State::partialFailure, take.error().toRawUTF8());
            require(session.error.isEmpty(), session.error.toRawUTF8());
            return take.state() == State::done && !session.busy() && session.showingPlayback()
                && view.isShowing() && !view.edits.isLocked() && controller.activityState() == ExportActivity::State::idle;
        });
        const auto& takes = doc.getProject().media->takes;
        require(takes.size() == count + 1 && takes.back().cam1AssetId.isNotEmpty()
                && takes.back().cam2AssetId.isNotEmpty() == bool(cam2) && takes.back().microphoneAssetIds.size() == 1,
                "Take did not publish the requested camera and microphone sources");
    }

    void openExport(bool finalVideo)
    {
        until([&] { return !session.busy() && controls.exportButton.isEnabled(); });
        click(controls.exportButton);
        require(dialog.isShowing(), "Export dialog did not open");
        if (finalVideo)
        {
            auto& tab = button(dialog, "최종본 뽑기");
            require(tab.isEnabled(), "Final video tab disabled");
            tab.setToggleState(true, juce::sendNotificationSync);
            require(videoChoice(dialog).isShowing(), "Final source selector missing");
        }
        else require(button(dialog, "소재 뽑기").getToggleState(), "Expected materials mode");
        auto& range = child<juce::ComboBox>(dialog, [](auto& c) { return c.getItemText(0) == ko("전체"); });
        require(range.getSelectedId() == 1, "Expected whole timeline");
    }

    ExportController::Status exportNow()
    {
        click(button(dialog, "내보내기"));
        until([&] { return !controller.busy() && !session.busy(); });
        auto result = controller.status();
        require(result.outputDirectory.isAChildOf(root), "Expected export into temporary project");
        return result;
    }
};

const Track* track(const RecorderProject& project, TrackKind kind)
{
    for (const auto& t : project.tracks) if (t.kind == kind) return &t;
    return nullptr;
}

// Read the published MP4, using the decoded NV12 observer from SmartExportTests.
void decodeCamera(const ExportController::Status& result, const ExportVerificationObserver& observer,
                  const char* name = "final.mp4")
{
    require(result.state == ExportController::State::completed, result.error.toRawUTF8());
    const auto file = result.outputDirectory.getChildFile(name);
    const auto row = juce::JSON::parse(result.outputDirectory.getChildFile("export-manifest.json"))["files"][0];
    require(file.existsAsFile() && row["name"].toString() == name && row["verified"] == juce::var(true), "Missing verified MP4");
    ExportActivity gate;
    ExportControl control(gate);
    FinalVideoExporter::verify(file, Sample(row["frameCount"]), Sample(row["renderedPcmSampleCount"]),
                               rate, {30, 1}, control, observer);
}

// The pattern's bars brighten from left to right. A clockwise quarter-turn
// makes them brighten from top to bottom, including when pillarboxed.
int pixelRotation(const AVFrame& frame)
{
    const auto luma = [&](int x, int y)
    {
        int sum = 0;
        for (int j = -10; j < 10; ++j) for (int i = -10; i < 10; ++i)
            sum += frame.data[0][(frame.height * y / 100 + j) * frame.linesize[0] + frame.width * x / 100 + i];
        return sum / 400;
    };
    const int dx = luma(80, 46) - luma(20, 46), dy = luma(46, 80) - luma(46, 20);
    require((std::max)(std::abs(dx), std::abs(dy)) > 70, "Missing orientation pattern");
    if (std::abs(dx) > std::abs(dy)) return dx > 0 ? 0 : 180;
    return dy > 0 ? 90 : 270;
}

void rotateCam1(App& app, int turns)
{
    juce::TextButton* rotate = nullptr;
    for (auto* card : app.controls.getChildren()) for (auto* c : card->getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*>(c); b && b->isShowing() && b->getButtonText() == ko("90° 회전"))
            rotate = b;
    require(rotate, "Missing cam1 rotation control");
    for (int i = 0; i < turns; ++i) click(*rotate);
}

void rotateBetweenTakes()
{
    App app;
    app.record();
    click(app.controls.recordTab);
    rotateCam1(app, 1);
    require(app.settings.get().cameraRotation[0] == 90, "Rotation button did not turn cam1");
    app.record();
    const auto& p = app.doc.getProject();
    const auto* lane = track(p, TrackKind::cam1);
    require(lane && lane->clips.items().size() == 2, "Need two recordings on cam1");
    const auto& clips = lane->clips.items();
    require(clips[0].timelineStartSample == 0 && clips[0].timelineEnd() == clips[1].timelineStartSample,
            "Recordings must be adjacent");
    std::array<int, 2> original{}, pixels{-1, -1};
    for (int i = 0; i < 2; ++i)
    {
        const auto* a = p.media->findAsset(clips[i].assetId);
        require(a, "Missing source asset");
        original[i] = MediaIndex().openVideo(app.root.getChildFile(a->relativePath), rate)->rotation;
    }
    require(original[0] == 0 && original[1] == 90, "Source MP4 rotations must be 0 and 90");
    app.openExport(true);
    const auto result = app.exportNow();
    require(result.state == ExportController::State::completed, result.error.toRawUTF8());
    const auto output = MediaIndex().openVideo(result.outputDirectory.getChildFile("final.mp4"), rate);
    ExportVerificationObserver observer;
    observer.video = [&](Sample n, const AVFrame& frame)
    {
        for (int i = 0; i < 2; ++i)
            if (n == Sample(output->frameAt(clips[i].timelineStartSample + clips[i].lengthSamples / 2)))
                pixels[i] = pixelRotation(frame);
    };
    decodeCamera(result, observer);
    require(pixels[0] >= 0 && pixels[1] >= 0, "Both clip midpoints must appear in final.mp4");
    const int first = (pixels[0] + output->rotation) % 360, second = (pixels[1] + output->rotation) % 360;
    std::cout << "  cam1 take rotations=" << original[0] << "/" << original[1] << " deg, final.mp4 matrix="
              << output->rotation << ", pixel rotations=" << pixels[0] << "/" << pixels[1] << ", displayed="
              << first << "/" << second << ", copied=" << result.manifest["files"][0]["copiedFrames"].toString()
              << "/" << output->packets.size() << " frames" << std::endl;
    require(first == original[0] && second == original[1], "Final MP4 must preserve each take's displayed orientation");
    const auto& sources = result.manifest["files"][0]["streamCopySources"];
    require(sources.size() == 2 && output->rotation == original[0], "First visible take must set the MP4 rotation");
    for (const auto& source : *sources.getArray())
        require((Sample(source["copiedFrames"]) > 0) == (source["assetId"].toString() == clips[0].assetId),
                "Only the matching take may be stream-copied");
}

void rotatedMaterials()
{
    App app;
    app.record(1); // outside the requested range
    for (int turns : {3, 2, 1}) // 270, 90, 180 degrees
    {
        click(app.controls.recordTab);
        rotateCam1(app, turns);
        app.record();
    }
    const auto& clips = track(app.doc.getProject(), TrackKind::cam1)->clips.items();
    const Sample start = rate * 3 / 2;
    app.view.edits.setRange(start, rate * 13 / 2);
    app.openExport(false);
    auto& range = child<juce::ComboBox>(app.dialog, [](auto& c) { return c.getItemText(1) == ko("선택 구간"); });
    range.setSelectedId(2, juce::sendNotificationSync);
    const auto result = app.exportNow();
    require(result.state == ExportController::State::completed, result.error.toRawUTF8());
    const auto output = MediaIndex().openVideo(result.outputDirectory.getChildFile("cam1.mp4"), rate);
    require(output->rotation == 270 && output->packets.size() == 150, "Use the first take inside the selected five seconds");
    std::array<int, 3> pixels{-1, -1, -1};
    ExportVerificationObserver observer;
    observer.video = [&](Sample n, const AVFrame& frame)
    {
        for (int i = 0; i < 3; ++i)
            if (n == Sample(output->frameAt(clips[i + 1].timelineStartSample + rate - start)))
            {
                pixels[i] = pixelRotation(frame);
                const auto* row = frame.data[0] + 400 * frame.linesize[0];
                const auto* uv = frame.data[1] + 200 * frame.linesize[1];
                require((row[600] < 22) == (i == 2) && row[700] > 22, "Only the quarter turn needs black side bars");
                require(uv[960] < 120 && uv[961] > 140, "Rotation must preserve the NV12 chroma pair");
            }
    };
    decodeCamera(result, observer, "cam1.mp4");
    require(pixels == std::array<int, 3>{0, 180, 270}, "Material MP4 must compensate each take relative to its own matrix");
}

void materialsAfterUndo()
{
    App app;
    app.record();
    const auto firstEnd = app.doc.getProject().activeTimelineEnd();
    require(!track(app.doc.getProject(), TrackKind::cam2), "First take must have cam1 only");
    click(app.controls.recordTab);
    app.enableCam2();
    app.record();
    require(track(app.doc.getProject(), TrackKind::cam2) && app.view.edits.enabled(TimelineAction::undo),
            "Need a second camera track and one undoable take");
    Access::button(app.view, TimelineAction::undo);
    until([&] { return app.session.showingPlayback() && !app.session.busy(); });
    const auto& p = app.doc.getProject();
    const auto* cam1 = track(p, TrackKind::cam1);
    const auto* mic = track(p, TrackKind::mic);
    require(p.activeTimelineEnd() == firstEnd && cam1 && mic && cam1->clips.items().size() == 1
            && mic->clips.items().size() == 1, "Undo did not restore first take");
    const bool hasCam2 = track(p, TrackKind::cam2) != nullptr;
    const bool original = p.media->takes.size() == 2 && p.media->takes.back().cam2AssetId.isNotEmpty();
    app.openExport(false);
    const auto result = app.exportNow();
    const auto exists = [&](const char* name) { return result.outputDirectory.getChildFile(name).existsAsFile(); };
    std::cout << "  after one Undo: cam2 track=" << hasCam2 << ", cam2 source retained=" << original
              << ", listed cameras=" << videoChoice(app.dialog).getNumItems() << ", export error=" << result.error
              << ", cam1.mp4=" << exists("cam1.mp4") << ", cam2.mp4=" << exists("cam2.mp4")
              << ", mic01.wav=" << exists("mic01.wav") << std::endl;
    require(result.state == ExportController::State::completed && exists("cam1.mp4") && exists("mic01.wav")
            && (hasCam2 || !exists("cam2.mp4")), "Materials must publish cam1 and mic01 after undoing the dual take");
    require(original && !hasCam2 && videoChoice(app.dialog).getNumItems() == 1,
            "The retained cam2 take is only for redo, not a final video choice");
}

void hideMicrophone(TimelineView& view)
{
    auto& header = child<TrackHeader>(Access::rows(view), [](auto& h)
    {
        for (auto* c : h.getChildren())
            if (auto* b = dynamic_cast<juce::TextButton*>(c); b && b->isShowing() && b->getButtonText() == ko("음소거"))
                return true;
        return false;
    });
    const auto now = juce::Time::getCurrentTime();
    const juce::Point<float> point{40, 14};
    header.mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
        juce::ModifierKeys(juce::ModifierKeys::rightButtonModifier), 1, 0, 0, 0, 0, &header, &header, now, point, now, 1, false));
    auto* menu = juce::Component::getCurrentlyModalComponent();
    require(menu, "Microphone context menu did not open");
    auto& hide = child<juce::Component>(*menu, [](auto& c)
    {
        const auto* handler = c.getAccessibilityHandler();
        return handler && handler->getTitle() == ko("트랙 숨기기");
    });
    require(hide.getAccessibilityHandler()->getActions().invoke(juce::AccessibilityActionType::press),
            "Hide track menu item unavailable");
}

void keepSelectedCamera()
{
    App app(true);
    app.record();
    app.openExport(true);
    auto& choice = videoChoice(app.dialog);
    require(choice.isEnabled() && choice.getNumItems() == 2, "Need two selectable cameras");
    choice.setSelectedId(2, juce::sendNotificationSync);
    require(choice.getText() == ko("캠2"), "Cam2 selection missing");
    const auto before = app.doc.getProject().editRevision;
    hideMicrophone(app.view);
    until([&]
    {
        const auto* mic = track(app.doc.getProject(), TrackKind::mic);
        return mic && mic->hidden;
    });
    app.waitBlocks(150); // leave the original window open across the dialog's 50 ms timer
    require(app.dialog.isShowing() && choice.isShowing(), "Original final export window closed");
    const auto selected = choice.getText();
    const auto result = app.exportNow();
    unsigned cam1 = 0, cam2 = 0;
    ExportVerificationObserver observer;
    observer.video = [&](Sample, const AVFrame& frame)
    {
        const auto id = probe::readPattern(frame.data[0], frame.linesize[0], frame.width, frame.height);
        if (id && id->camera == 1) ++cam1;
        if (id && id->camera == 2) ++cam2;
    };
    decodeCamera(result, observer);
    std::cout << "  hide mic: revision=" << before << " -> " << result.editRevision << ", cam2 -> " << selected
              << ", manifest=" << result.manifest["files"][0]["videoSource"].toString()
              << ", final.mp4 decoded IDs: cam1=" << cam1 << ", cam2=" << cam2 << std::endl;
    require(selected == ko("캠2") && cam2 > 0 && !cam1, "Hiding a microphone must keep cam2 selected and export cam2");
}

void keepAudioAndRange()
{
    recorder_audio_fixture::Fixture source;
    App app;
    check(app.doc.adopt(source.project, source.root.getChildFile("project.recorder"), {}));
    for (const auto* name : {"mix-a.wav", "mix-b.wav"})
    {
        const auto file = source.root.getChildFile(name);
        recorder_audio_fixture::writePcm24(file, rate, source.pcm[0], 0, 5 * rate);
        AudioImportControl control;
        std::unique_ptr<PreparedAudioImport> prepared;
        check(AudioImport::prepare({file, source.root, app.doc.getProject().projectId, rate, 0}, control, prepared));
        check(commitImportedAudio(app.doc, *prepared, control));
    }
    app.openExport(true);
    auto& mode = child<juce::ComboBox>(app.dialog, [](auto& c) { return c.getItemText(1) == ko("개별 마이크"); });
    auto& mic = child<juce::ComboBox>(app.dialog, [](auto& c) { return c.getItemText(1).startsWith(ko("마이크 2")); });
    auto& file = child<juce::ComboBox>(app.dialog, [](auto& c) { return c.getItemText(1) == "mix-b"; });
    auto& range = child<juce::ComboBox>(app.dialog, [](auto& c) { return c.getItemText(0) == ko("전체"); });
    auto& start = child<juce::TextEditor>(app.dialog, [](auto& e) { return e.getTooltip() == ko("선택 구간 시작 (초)"); });
    auto& end = child<juce::TextEditor>(app.dialog, [](auto& e) { return e.getTooltip() == ko("선택 구간 끝 (초)"); });
    mode.setSelectedId(2, juce::sendNotificationSync);
    mic.setSelectedId(2, juce::sendNotificationSync);
    range.setSelectedId(2, juce::sendNotificationSync);
    start.setText("1.25"); end.setText("3.75");
    app.waitBlocks(100);
    check(app.view.edits.setTrackListening(source.project.tracks[3].trackId, false));
    app.waitBlocks(100);
    require(mic.isShowing() && mic.getSelectedId() == 2 && start.getText() == "1.25" && end.getText() == "3.75",
            "Muting must preserve the microphone and manual seconds");
    mode.setSelectedId(3, juce::sendNotificationSync);
    file.setSelectedId(2, juce::sendNotificationSync);
    check(app.view.edits.addMarker("verse"));
    app.waitBlocks(100);
    require(file.isShowing() && file.getText() == "mix-b", "Adding a marker must retain the completed mix");
    check(app.doc.performEdit("Remove first mix", [](EditState& e) { e.tracks[4].clips.edit().clear(); }));
    until([&] { return file.getNumItems() == 1; });
    require(file.getText() == "mix-b" && start.getText() == "1.25" && end.getText() == "3.75",
            "A changed list position must preserve the selected mix and manual seconds");
    check(app.doc.undo());
    until([&] { return file.getNumItems() == 2; });
    require(file.getText() == "mix-b", "Undo must keep the same mix when its position changes back");
    check(app.doc.performEdit("Remove selected mix", [](EditState& e) { e.tracks[5].clips.edit().clear(); }));
    until([&] { return file.getNumItems() == 1; });
    check(app.view.edits.addMarker("chorus"));
    app.waitBlocks(100);
    require(!file.getSelectedId() && !button(app.dialog, "내보내기").isEnabled(),
            "Removing the selected mix must require a new choice even after another edit");
}

void previewFromRecordTab()
{
    App app;
    app.record(4);
    click(app.controls.recordTab);
    require(!app.view.isShowing() && !app.session.showingPlayback(), "Expected recording tab without timeline playback");
    app.openExport(false);
    auto& listen = listenButton(app.dialog);
    const auto initial = listen.getButtonText();
    require(initial == ko("선택 소스 미리 듣기"), "Initial listen button text");
    const auto before = app.feed->audible.load();
    click(listen);
    until([&] { return app.feed->audible >= before + 100; });
    require(app.dialog.previewActive() && listen.getButtonText() == ko("미리 듣기 정지"), "Preview did not play");
    click(listen);
    const auto stopped = app.feed->audible.load();
    app.waitBlocks(200);
    const auto silent = app.feed->audible.load() == stopped && !app.dialog.previewActive();
    const auto label = listen.getButtonText();
    click(listen);
    app.waitBlocks(150);
    const auto heard = app.feed->audible.load() - stopped;
    std::cout << "  record tab: " << initial << ", after Stop + 2 s: silent=" << silent << ", button=" << label
              << ", same button clicked again: active=" << app.dialog.previewActive()
              << ", audible 10 ms blocks=" << heard << std::endl;
    require(silent && label == initial && app.dialog.previewActive() && heard > 0,
            "After preview stops the button must offer to start listening again");
    until([&] { return !app.dialog.previewActive(); });
    require(listen.isEnabled() && listen.getButtonText() == initial, "End of playback must restore the listen button");
    click(listen);
    require(listen.isEnabled() && listen.getButtonText() == ko("미리 듣기 정지"), "Preparation must be stoppable");
    click(button(app.dialog, "취소"));
    until([&] { return !app.dialog.previewActive(); });
    require(listen.isEnabled() && listen.getButtonText() == initial, "Cancel must restore the listen button");
}

void previewAfterReconnect()
{
    App app;
    app.record(3);
    click(app.controls.recordTab);
    app.feed.reset(); // no more output callbacks, but the last device format is still published
    app.audio.deviceDiscontinuity();
    require(app.session.audioNeedsReopen() && app.session.deviceInfo().sampleRate == rate
            && app.session.deviceInfo().bufferFrames == block, "Expected stale ASIO format after unplug");
    app.openExport(false);
    auto& listen = listenButton(app.dialog);
    require(!listen.isEnabled() && !app.dialog.previewActive(), "Disconnected ASIO must disable materials preview");
    const auto result = app.exportNow();
    require(result.state == ExportController::State::completed && result.outputDirectory.getChildFile("mic01.wav").existsAsFile(),
            "Materials export must work without ASIO");

    check(app.audio.openSynthetic(rate, block, 1, 2));
    app.feed = std::make_unique<AudioFeed>(app.audio);
    until([&] { return listen.isEnabled(); });
    click(listen);
    until([&] { return app.feed->audible >= 100; });
    require(app.dialog.previewActive(), "Reconnected ASIO must play the microphone preview");

    app.feed.reset();
    app.audio.deviceDiscontinuity();
    until([&] { return !app.dialog.previewActive(); });
    require(!listen.isEnabled() && listen.getButtonText() == ko("선택 소스 미리 듣기"),
            "Unplugging must stop preview without a final output callback");
}

void finalPreviewAfterReset()
{
    recorder_audio_fixture::Fixture source;
    App app;
    check(app.doc.adopt(source.project, source.root.getChildFile("project.recorder"), {}));
    app.openExport(true);
    auto& listen = listenButton(app.dialog);
    click(listen);
    until([&] { return app.feed->audible >= 100; });
    app.audio.deviceDiscontinuity(RecorderAudioEngine::Error::asioReset);
    app.waitBlocks(100); // callback activity alone does not mean the device has been reapplied
    require(app.session.audioNeedsReopen() && !app.dialog.previewActive() && !listen.isEnabled()
            && listen.getButtonText() == ko("선택 소스 미리 듣기") && button(app.dialog, "내보내기").isEnabled(),
            "Final preview must stop and stay disabled after reset until Apply");
}
}

int runAudit1213T5vTests()
{
    juce::ScopedJuceInitialiser_GUI gui;
    recorder_test::Suite suite;
    suite.test("audit1213 T5v-1: final MP4 after rotating cam1 between takes", rotateBetweenTakes);
    suite.test("Selected cam1 material keeps the first visible orientation and fits later takes", rotatedMaterials);
    suite.test("audit1213 T5v-3: export materials after undoing first dual take", materialsAfterUndo);
    suite.test("audit1213 T5v-5: keep cam2 when hiding a microphone", keepSelectedCamera);
    suite.test("Keep the individual microphone, completed mix and manual seconds across edits", keepAudioAndRange);
    suite.test("audit1213 T5v-8: stop and restart preview on recording tab", previewFromRecordTab);
    suite.test("Materials export while ASIO is offline, then preview after reconnect", previewAfterReconnect);
    suite.test("Final preview stops on ASIO reset even if callbacks resume", finalPreviewAfterReset);
    std::cout << "audit1213-t5v: " << suite.passed << " passed, " << suite.failed << " failed (synthetic inputs, NVENC)\n";
    return suite.failed ? 1 : 0;
}
