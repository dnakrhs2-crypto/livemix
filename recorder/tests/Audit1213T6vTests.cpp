#include <juce_gui_extra/juce_gui_extra.h>
#include "TestSupport.h"
#include "CrashFixtures.h"
#include "app/RecorderLifecycle.h"
#include "app/RecorderPowerMonitor.h"
#include "app/RecorderUpdater.h"
#include "capture/MfCameraCapture.h"
#include "capture/PreviewRecovery.h"
#include "export/ExportController.h"
#include "media/ThumbnailCache.h"
#include "model/SafeFileWrite.h"
#include "playback/TimelineTransport.h"
#include "playback/VideoPlaybackEngine.h"
#include "record/DubbingController.h"
#include "storage/EditJournal.h"
#include "storage/IoHealth.h"
#include "ui/AudioImportPanel.h"
#include "ui/RecordView.h"
#include "ui/ShortcutSettingsPanel.h"
#include "ui/TimelineView.h"
#include "video/PreviewPresenter.h"
#include <chrono>
#include <thread>
#include <tuple>

// Compile the UI and its coordinator together so both see the same synthetic
// device list and open results. The engine, document, take and recovery are real.
namespace auditT6v
{
namespace gocue { namespace SafeFileWrite = ::gocue::SafeFileWrite; }
namespace gocue::recorder
{
using namespace ::gocue::recorder;
constexpr auto streamCam = "fixture-streamcam", c920 = "fixture-c920";
constexpr auto pcm = "synthetic-native-PCM", exclusive = "Exclusive ASIO";
constexpr auto modeText = "NV12 1920x1080 30/1";

struct RecorderAudioEngine : ::gocue::recorder::RecorderAudioEngine
{
    static juce::StringArray deviceNames() { return {pcm, exclusive}; }
    bool unplugged = false, occupied = false;
    unsigned forcedRate = 0;
    int attempts = 0;
    juce::String driver;
    juce::Result openDevice(const juce::String& name, unsigned rate, int frames)
    {
        ++attempts;
        if (unplugged) return juce::Result::fail("ASIO disconnected");
        if (name == exclusive && occupied) return juce::Result::fail("ASIO device in use");
        driver = name;
        return openSynthetic(forcedRate ? forcedRate : rate, unsigned(frames), 2, 2);
    }
    DeviceInfo deviceInfo() const
    {
        auto info = ::gocue::recorder::RecorderAudioEngine::deviceInfo();
        if (info.sampleRate)
        {
            info.name = driver;
            info.inputNames = juce::StringArray{"In 1", "In 2"};
            info.outputNames = juce::StringArray{"Out 1", "Out 2"};
            info.availableBuffers = {256, 512};
        }
        return info;
    }
};
struct MfCameraCapture : ::gocue::recorder::MfCameraCapture
{
    using ::gocue::recorder::MfCameraCapture::MfCameraCapture;
    inline static std::atomic<bool> c920Connected{true};
    std::uint64_t id = 0;
    CaptureOpenInfo start(const std::string& link, CameraMode mode, bool)
    {
        if (link == c920 && !c920Connected) throw std::runtime_error("C920 disconnected");
        id = link == streamCam ? 1 : 2;
        return {mode, mode};
    }
    bool finished() const { return false; }
    std::uint64_t generation() const { return id; }
};
}
#include "../src/app/RecorderSession.cpp"
#include "LifecycleFixtures.h"
#include "../src/ui/AudioSettingsPanel.cpp"
#include "../src/ui/CameraSettingsPanel.cpp"
#include "../src/ui/MainComponent.cpp"
#include "../src/ui/ProjectDialogs.cpp"
#include "../src/ui/ExportDialog.cpp"
#include "../src/ui/DemoAutomation.cpp"
}

namespace auditT6v::gocue::recorder
{
using recorder_test::require;
using recovery::check;
using State = TakeController::State;

struct Project
{
    juce::File root = crashFixture::directory("audit1213-t6v");
    juce::File config = root.getChildFile("settings");
    juce::File file = root.getChildFile("project/project.recorder");

    explicit Project(bool dual = false)
    {
        check(file.getParentDirectory().createDirectory());
        RecorderProject project;
        project.name = "T6v"; project.fps = {30, 1};
        check(RecorderSerializer::writeCheckpoint(file, project));
        UserSettings s;
        s.asioDeviceId = pcm; s.bufferSize = 512;
        s.cameraEnabled = {true, dual}; s.cameraDeviceIds = {streamCam, c920};
        s.cameraModes.fill(modeText);
        s.physicalInputs = {0, 1}; s.output = {false, 0, 1}; s.audioDefaultsApplied = true;
        RecorderSettings saved(config);
        check(saved.set(s)); check(saved.save().get());
    }
    ~Project()
    {
        MfCameraCapture::c920Connected = true;
        if (!root.deleteRecursively()) std::cerr << "Cleanup failed: " << root.getFullPathName() << '\n';
    }
};

template<class T, class Match>
T* findControl(juce::Component& parent, Match match)
{
    for (auto* child : parent.getChildren())
    {
        if (auto* c = dynamic_cast<T*>(child); c && match(*c)) return c;
        if (auto* c = findControl<T>(*child, match)) return c;
    }
    return nullptr;
}
template<class T, class Match>
T& control(juce::Component& parent, Match match)
{
    if (auto* c = findControl<T>(parent, match)) return *c;
    throw std::runtime_error("Missing UI control");
}
void click(juce::Button& button)
{
    require(button.isShowing() && button.isEnabled() && !button.isCurrentlyBlockedByAnotherModalComponent(),
            ("Cannot click " + button.getButtonText()).toRawUTF8());
    if (button.getClickingTogglesState())
        button.setToggleState(!button.getToggleState(), juce::sendNotificationSync);
    else button.onClick();
}
void select(juce::ComboBox& box, int id)
{
    require(box.isEnabled() && box.isShowing() && box.indexOfItemId(id) >= 0 && box.isItemEnabled(id), "Choice unavailable");
    box.setSelectedId(id, juce::sendNotificationSync);
}

// Keep the real MainComponent timer running (including the 33 ms refresh).
// Pump the hidden desktop as in ShortcutExceptionTests. Supply PCM on the
// device's sample clock while the application does its normal asynchronous work.
struct ShortcutExceptionTestAccess
{
    struct SavedSettings : RecorderSettings
    {
        explicit SavedSettings(const juce::File& folder) : RecorderSettings(folder) { check(load()); }
    };
    lifecycleFixture::Faults faults;
    SavedSettings settings;
    RecorderDocument doc;
    MainComponent main{doc, settings, [this] { return std::make_unique<lifecycleFixture::Camera>(faults); }};
    RecorderSession& session = main.session;
    RecorderAudioEngine& audio = session.audioEngine();
    TakeController& take = session.takeController();
    RecordView& view = main.recordView;
    TimelineView& timeline = main.timelineView;
    Sample base = 0, position = 0;
    std::uint64_t sequence = 0;
    unsigned resets = 0;
    int opened = 0;

    explicit ShortcutExceptionTestAccess(Project& project, bool offline = false) : settings(project.config)
    {
        exception_test::cameraWorker = []
        {
            const auto mode = CameraMode::parse(modeText);
            std::vector<CameraDevice> devices{{"1", "StreamCam", streamCam, {}, {mode}}};
            if (MfCameraCapture::c920Connected) devices.push_back({"2", "C920", c920, {}, {mode}});
            std::promise<std::vector<CameraDevice>> result;
            result.set_value(std::move(devices));
            return result.get_future();
        };
        audio.unplugged = offline;
        // The main window must accept focus even with modeless settings open.
        // An unfocused JUCE label commits immediately on the first text change.
        main.addToDesktop(0);
        main.setVisible(true);
        main.toFront(true);
        main.initialiseProject(project.file, false);
        settle();
        require(doc.getFile() == project.file, "Open isolated project");
        if (!offline) awaitRecordButton();
    }
    ~ShortcutExceptionTestAccess() { exception_test::cameraWorker = {}; }

    void callbacks()
    {
        const auto& info = session.deviceInfo();
        if (session.configuring() || !info.sampleRate) return;
        if (opened != audio.attempts)
        {
            opened = audio.attempts; base = qpcNow(); sequence = position = resets = 0;
        }
        const auto frames = resets ? 256u : info.bufferFrames;
        require(frames && frames <= 512, "Unexpected buffer");
        const auto now = qpcNow();
        while (base + position * qpcFrequency() / info.sampleRate <= now)
        {
            BlockStamp stamp{};
            stamp.samplePosition = position; stamp.sequence = sequence++; stamp.resets = resets;
            stamp.flags = samplePositionValid | latenciesValid;
            stamp.numSamples = frames; stamp.sampleRate = info.sampleRate;
            stamp.callbackQpc = base + position * qpcFrequency() / info.sampleRate;
            std::uint8_t raw[2][512 * 3]{};
            float in[2][512]{}, left[512]{}, right[512]{};
            NativeInputView views[2]{};
            for (unsigned i = 0; i < info.activeToPhysical.size(); ++i)
            {
                const auto physical = info.activeToPhysical[i];
                for (unsigned n = 0; n < frames; ++n)
                {
                    const auto value = crashFixture::pcm(position + n, physical);
                    WavTrackWriter::packPcm24(value, raw[i] + n * 3);
                    in[i][n] = float(value) / 8388608.0f;
                }
                views[i] = {raw[i], int(i), physical, nativeFormatForAsio(17)};
            }
            const float* input[]{in[0], in[1]}; float* output[]{left, right};
            audio.processBlock(stamp, views, unsigned(info.activeToPhysical.size()), input, output, 2);
            position += frames;
        }
    }
    template<class F> void until(F ready, const char* why)
    {
        const auto deadline = IoHealth::now() + 20000;
        while (!ready())
        {
            if (IoHealth::now() >= deadline)
                throw std::runtime_error((juce::String(why) + " | " + take.statusText() + " " + session.error + " " + main.banner).toStdString());
            callbacks();
            MSG message{};
            for (int i = 0; i < 100 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i)
            { TranslateMessage(&message); DispatchMessageW(&message); }
            if (!ready()) MsgWaitForMultipleObjects(0, nullptr, FALSE, 5, QS_ALLINPUT);
        }
    }
    void display()
    {
        const auto previous = main.lastUi;
        until([&] { return main.lastUi != previous; }, "Wait for UI refresh");
    }
    void settle()
    {
        until([&] { return !main.fileWork.valid() && !session.busy() && !main.settingsWork.valid() && !main.settingsPending; },
              "Wait for project and device settings");
        display();
    }
    void awaitRecordButton()
    { until([&] { return view.startButton.isEnabled() && session.readyToRecord(); }, "Wait for record button"); }
    SettingsForm& openSettings()
    {
        click(view.settingsButton);
        require(main.settingsWindow && main.settingsWindow->isVisible(), "Open settings");
        auto& form = *static_cast<SettingsForm*>(main.settingsWindow->getContentComponent());
        until([&] { return !form.camera.scanning(); }, "Wait for synthetic camera list");
        return form;
    }
    void start()
    {
        awaitRecordButton();
        click(view.startButton);
        until([&] { return take.state() == State::recording && session.elapsed() >= 48000; }, "Record one second");
        display();
    }
    void disconnectSecond()
    {
        require(session.cameraReady(1), "Camera 2 initially connected");
        MfCameraCapture::c920Connected = false;
        session.cameras[1]->capture->disconnect();
        const auto at = session.elapsed();
        until([&] { return take.cameraDisconnected(1) && session.elapsed() >= at + 48000; }, "Continue with camera 1");
        require(session.cameraReady(0) && take.state() == State::recording, "Camera 1 did not continue");
    }
    void stop()
    {
        click(view.stopButton);
        settle();
        require(main.timeline && doc.getProject().media->takes.size() == 1, "Take was not placed on the timeline");
    }
    juce::File folder() const
    {
        const auto& t = doc.getProject().media->takes.back();
        return doc.getFile().getParentDirectory().getChildFile("media/takes/" + juce::Uuid(t.takeId).toDashedString());
    }
    juce::String status()
    {
        return control<juce::Label>(view, [](const auto& label) { return label.getText().contains(ko("남은 공간")); }).getText();
    }
    juce::Label* noticeLabel()
    {
        for (auto* c : view.getChildren())
            if (auto* l = dynamic_cast<juce::Label*>(c); l && !l->getBounds().isEmpty() && l->getBounds() == view.noticeBounds())
                return l;
        return nullptr;
    }
    juce::String notice()
    {
        const auto* label = noticeLabel();
        return label ? label->getText() : juce::String();
    }
    juce::Label& name(unsigned slot)
    {
        return control<juce::Label>(view, [slot](const auto& label) { return label.getText() == ko("마이크 ") + juce::String(slot); });
    }
    void marker()
    {
        require(timeline.isVisible() && !doc.isRecordingStructureLocked(), "Timeline is not editable");
        timeline.onScrub(24000, true);
        display();
        click(control<juce::TextButton>(timeline, [](const auto& b) { return b.getButtonText() == TimelineEditController::text(TimelineAction::addMarker); }));
        auto* prompt = main.markerWindow.getComponent();
        require(prompt && prompt->isCurrentlyModal(), "Open marker dialog");
        prompt->getTextEditor("markerName")->setText("Keep");
        prompt->triggerButtonClick(ko("확인"));
        until([&] { return !main.markerWindow; }, "Confirm marker");
        display();
        const auto& markers = doc.getProject().markers;
        require(doc.isDirty() && markers.size() == 1 && markers.front().name == "Keep" && markers.front().sample == 24000,
                "Create an unsaved marker at 0.5 seconds");
    }
    juce::TextButton& retry() { return main.retryButton; }
    juce::String audioFooter() const { return main.footerLabels[0].getText(); }
};
using App = ShortcutExceptionTestAccess;

int wavCount(const App& app, const juce::String& mic)
{
    return app.folder().getChildFile("audio/" + mic).findChildFiles(juce::File::findFiles, false, "*.wav").size();
}

void retryEdits()
{
    Project project(true);
    App app(project);
    app.start();
    app.disconnectSecond();
    app.stop();
    require(app.take.state() == State::partialFailure && app.status().contains(ko("일부 자료 저장"))
            && app.folder().getChildFile("cam1.mp4").getSize() > 0 && wavCount(app, "mic01"), "Expected a usable partial take");
    app.marker();
    const auto before = app.doc.snapshot();
    const auto depth = app.doc.getHistory().undoDepth();
    require(depth > 0, "Missing marker edit before retry");
    click(app.retry());
    app.settle();
    const auto& after = app.doc.getProject();
    const auto& markers = after.markers;
    std::cout << "  retry: " << app.take.statusText() << " takes=" << after.media->takes.size()
              << " markers=1->" << markers.size() << " undo=" << depth << "->" << app.doc.getHistory().undoDepth()
              << " dirty=" << app.doc.isDirty() << " recovery=" << app.doc.getRecoveryMessage() << '\n';
    require(after.projectId == before->projectId && after.media->takes.size() == 1
            && after.media->takes.front().takeId == before->media->takes.front().takeId, "Unexpected project after retry");
    require(markers.size() == 1 && markers.front().name == "Keep" && markers.front().sample == 24000
            && app.doc.getHistory().undoDepth() == depth, "Retry discarded the marker or its undo history");
    require(!app.doc.isDirty() && app.doc.getRecoveryMessage().isNotEmpty()
            && after.media->findAsset(after.media->takes.front().cam1AssetId)->mediaGeneration
                > before->media->findAsset(before->media->takes.front().cam1AssetId)->mediaGeneration,
            "Retry must complete recovery, not leave the old document untouched");
    const auto recovered = after.media;
    check(app.doc.undo());
    require(app.doc.getProject().markers.empty() && app.doc.getProject().media == recovered, "Undo changed recovered media");
    check(app.doc.redo());
    require(app.doc.getProject().markers.size() == 1 && app.doc.getProject().markers.front().markerId == before->markers.front().markerId
            && app.doc.getProject().media == recovered, "Redo lost the original marker or recovered media");
}

void micWhileSettingsOpen()
{
    Project project;
    App app(project);
    auto& arm = control<juce::ToggleButton>(*app.name(2).getParentComponent(),
        [](const auto& button) { return button.getButtonText() == ko("녹음"); });
    require(arm.getToggleState(), "Second input initially armed");
    click(arm);
    app.settle();
    require(!app.settings.get().microphoneArmed[1], "Disarm microphone 2");
    auto& form = app.openSettings();
    app.main.toFront(true);
    click(arm);
    app.settle();
    require(arm.getToggleState() && app.settings.get().microphoneArmed[1] && app.audio.armedMicrophones().size() == 2,
            "Rearm both microphones while settings is open");
    form.getTopLevelComponent()->toFront(true);
    auto& buffer = control<juce::ComboBox>(form.audio, [](const auto& box) { return box.isTextEditable(); });
    select(buffer, 256);
    app.settle();
    require(app.session.deviceInfo().bufferFrames == 256, "New buffer was not applied");
    click(form.close);
    app.start();
    app.stop();
    const auto first = wavCount(app, "mic01"), second = wavCount(app, "mic02");
    const auto sources = app.doc.getProject().media->takes.front().microphoneAssetIds.size();
    std::cout << "  buffer=512->256 mic2=off->on->" << (arm.getToggleState() ? "on" : "off")
              << " savedArm=" << app.settings.get().microphoneArmed[1] << " micAssets=" << sources
              << " mic01/wav=" << first << " mic02/wav=" << second << '\n';
    require(app.take.state() == State::done && first > 0, "Normal recording of microphone 1");
    require(arm.getToggleState() && app.settings.get().microphoneArmed[1] && sources == 2 && second > 0,
            "Buffer edit lost the current microphone 2 selection or its WAV");
}

void swapOutputs()
{
    Project project;
    App app(project);
    auto& form = app.openSettings();
    app.main.toFront(true);
    click(control<juce::ToggleButton>(*app.name(2).getParentComponent(),
        [](const auto& b) { return b.getButtonText() == ko("녹음"); }));
    app.settle();
    auto& name = app.name(1);
    name.showEditor();
    auto* editor = name.getCurrentTextEditor();
    require(editor && editor->hasKeyboardFocus(false), "Open microphone editor with modeless settings");
    editor->insertTextAtCaret("Mina");
    editor->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
    app.settle();
    form.getTopLevelComponent()->toFront(true);
    auto& left = control<juce::ComboBox>(form.audio, [](const auto& b) { return b.getText().endsWith("Out 1"); });
    auto& right = control<juce::ComboBox>(form.audio, [](const auto& b) { return b.getText().endsWith("Out 2"); });
    auto& mono = control<juce::ToggleButton>(form.audio, [](const auto& b) { return b.getButtonText() == ko("모노 출력"); });
    const auto checkPair = [&](int l, int r)
    {
        app.settle();
        const auto& out = app.settings.get().output;
        require(!out.mono && out.left == l && out.right == r && left.getSelectedId() == l + 2 && right.getSelectedId() == r + 2,
                "Displayed and applied stereo pair must agree");
        require(!app.settings.get().microphoneArmed[1] && app.audio.armedMicrophones() == std::vector<unsigned>{1},
                "Output edit rearmed the second microphone");
        require(app.settings.get().microphoneNames[0] == "Mina", "Output edit discarded the microphone name");
    };
    select(left, 3);
    checkPair(1, 0);
    click(mono);
    app.settle();
    require(app.settings.get().output.mono && app.settings.get().output.monoChannel == 1, "Mono uses the left output");
    click(mono);
    checkPair(1, 0);
    select(right, 3);
    checkPair(0, 1);
    click(form.close);
    app.start();
    require(!name.isEditableOnDoubleClick(), "Microphone name can be edited during recording");
    app.stop();
    const auto& tracks = app.doc.getProject().tracks;
    require(std::any_of(tracks.begin(), tracks.end(), [](const auto& t)
            { return t.kind == TrackKind::mic && t.microphoneIndex == 0 && t.name == "Mina"; }),
            "Recording lost the microphone name from the main window");
}

// Both the placeholder and REC are painted directly onto the camera cards.
std::vector<juce::Component*> cards(RecordView& view)
{
    std::vector<juce::Component*> result;
    for (auto* card : view.getChildren())
        if (findControl<juce::HWNDComponent>(*card, [](auto&) { return true; }))
            result.push_back(card);
    require(result.size() == 2, "Expected two camera cards");
    if (result[0]->getX() > result[1]->getX()) std::swap(result[0], result[1]);
    return result;
}
int badgePixels(juce::Component& card)
{
    const auto image = card.createComponentSnapshot(card.getLocalBounds().removeFromTop(34));
    int pixels = 0;
    for (int y = 0; y < image.getHeight(); ++y)
        for (int x = 0; x < image.getWidth(); ++x)
            if (image.getPixelAt(x, y) == Palette::recording) ++pixels;
    return pixels;
}
bool showsDisabledText(juce::Component& card)
{
    // Render the disabled caption at the same size with the same installed
    // fonts. Ignore the heading with the rotation button and REC indicator.
    RecordView reference;
    reference.setCamera(1, {}, ko("캠2 사용 안 함 · 설정에서 연결"), false);
    auto* disabled = cards(reference)[1];
    disabled->setSize(card.getWidth(), card.getHeight());
    const auto body = card.getLocalBounds().withTrimmedTop(34);
    const auto actual = card.createComponentSnapshot(body), expected = disabled->createComponentSnapshot(body);
    require(actual.isValid() && expected.isValid(), "Camera text snapshots");
    for (int y = 0; y < actual.getHeight(); ++y)
        for (int x = 0; x < actual.getWidth(); ++x)
            if (actual.getPixelAt(x, y) != expected.getPixelAt(x, y)) return false;
    return true;
}
void missingCameraBadge()
{
    Project project(true);
    MfCameraCapture::c920Connected = false;
    App app(project);
    require(app.settings.get().cameraEnabled[1] && !app.session.cameraReady(1), "Saved camera 2 must be missing at launch");
    const auto camera = cards(app.view);
    const auto idle1 = badgePixels(*camera[0]), idle2 = badgePixels(*camera[1]);
    app.start();
    const auto live1 = badgePixels(*camera[0]), live2 = badgePixels(*camera[1]);
    const auto disabled = showsDisabledText(*camera[1]);
    const auto message = app.notice();
    app.stop();
    const auto& t = app.doc.getProject().media->takes.front();
    const auto files = app.folder().findChildFiles(juce::File::findFiles, false, "cam2*.mp4").size();
    std::cout << "  REC pixels: cam1=" << idle1 << "->" << live1 << " cam2=" << idle2 << "->" << live2
              << " disabledText=" << disabled
              << " cam2 files=" << files << " cam2 asset=" << t.cam2AssetId.isNotEmpty() << " notice=" << message << '\n';
    require(app.folder().getChildFile("cam1.mp4").getSize() > 0 && t.cam2AssetId.isEmpty() && files == 0
            && live1 > idle1, "Expected only camera 1 to record");
    require(live2 == idle2 && !disabled, "Missing camera displayed REC or the disabled caption");
}

void liveInputWarning(bool disconnectDuringRecording)
{
    Project project(true);
    MfCameraCapture::c920Connected = disconnectDuringRecording;
    App app(project);
    require(app.settings.get().cameraEnabled[1] && app.session.cameraReady(1) == disconnectDuringRecording,
            "Expected saved dual-camera settings and the requested cam2 connection");
    app.start();
    if (disconnectDuringRecording) app.disconnectSecond();
    const auto previous = disconnectDuringRecording ? ko("캠2 연결이 끊겼습니다. 캠1과 원본 녹음은 계속됩니다.")
                                                    : ko("캠2 연결을 확인하세요. 캠1으로 녹화합니다.");
    require(app.notice() == previous && app.take.cameraRecording(0), "Expected cam2 guidance while cam1 records");

    app.faults.cam1SignalLost = true;
    app.display();
    const auto* label = app.noticeLabel();
    require(app.session.cameraReady(0) && !app.take.cameraRecording(0) && label
            && label->getText() == ko("캠1 영상 입력이 끊겼습니다.")
            && label->findColour(juce::Label::textColourId) == noticeColour(NoticeKind::failure),
            "Live cam1 input loss must replace cam2 guidance with a failure notice");

    app.faults.cam1SignalLost = false;
    app.display();
    require(app.take.cameraRecording(0) && app.notice() == previous, "Restored cam1 must bring back cam2 guidance");
    app.stop();
}

void reconnectAfterBusy()
{
    Project project;
    App app(project);
    auto& form = app.openSettings();
    auto& devices = control<juce::ComboBox>(form.audio, [](const auto& box) { return box.getComponentID() == "audioDevice"; });
    app.audio.occupied = true;
    select(devices, 2);
    app.settle();
    require(form.error.getText().contains("ASIO device in use") && !app.session.deviceInfo().sampleRate
            && app.settings.get().asioDeviceId == exclusive, "First open of the selected device must fail");
    click(form.close);
    app.audio.occupied = false;
    auto& retry = app.openSettings();
    int outputs = 0, choices = 0;
    for (auto* c : retry.audio.getChildren())
        if (auto* box = dynamic_cast<juce::ComboBox*>(c); box && box->getNumItems() && box->getItemText(0) == ko("선택 안 함"))
        { ++outputs; choices += box->getNumItems() - 1; }
    const auto attempts = app.audio.attempts;
    click(retry.apply);
    app.settle();
    const auto& info = app.session.deviceInfo();
    std::cout << "  output lists=" << outputs << " available channels=" << choices
              << " retry opens=" << app.audio.attempts - attempts << " Fs=" << info.sampleRate
              << " message=" << retry.error.getText() << '\n';
    require(info.name == exclusive && info.sampleRate && app.settings.get().output.left == 0 && app.settings.get().output.right == 1,
            "Apply could not reopen the released device and select its outputs");
    require(app.audio.armedMicrophones() == std::vector<unsigned>{1} && info.activeToPhysical == std::vector<int>{0},
            "First successful open must also default to input 1");
    select(control<juce::ComboBox>(retry.audio, [](const auto& b) { return b.getComponentID() == "microphoneInput1"; }), 1);
    app.settle();
    app.audio.occupied = true;
    click(retry.apply);
    app.settle();
    require(!app.session.deviceInfo().sampleRate, "Lose the configured device");
    app.audio.occupied = false;
    click(retry.apply);
    app.settle();
    require(app.session.deviceInfo().sampleRate && app.session.deviceInfo().activeToPhysical.empty()
            && app.audio.armedMicrophones().empty(), "Reopening restored an explicitly disabled input");
}

void applyWithOtherDeviceMissing()
{
    Project project(true);
    MfCameraCapture::c920Connected = false;
    App app(project);
    app.start();
    app.stop(); // Media fixes the project's sample rate.
    auto& form = app.openSettings();
    app.audio.forcedRate = 44100;
    click(form.apply);
    app.settle();
    require(form.error.getText().contains("48000") && form.error.getText().contains("44100")
            && !app.session.readyToRecord(), "Fixed-rate mismatch did not show both rates");
    app.audio.forcedRate = 0;
    const auto attempts = app.audio.attempts;
    click(form.apply);
    app.settle();
    require(app.audio.attempts == attempts + 1 && app.session.deviceInfo().sampleRate == 48000
            && app.session.cameraReady(0) && !app.session.cameraReady(1)
            && app.settings.get().cameraEnabled[1], "Missing camera blocked audio Apply or changed camera settings");
    app.audio.occupied = true;
    select(control<juce::ComboBox>(form.audio, [](const auto& b) { return b.getComponentID() == "audioDevice"; }), 2);
    app.settle();
    require(!app.session.deviceInfo().sampleRate, "First ASIO open must fail");
    form.tabs.setCurrentTabIndex(1);
    click(control<juce::ToggleButton>(form.camera, [](const auto& b) { return b.getButtonText() == ko("캠2 사용"); }));
    click(form.apply);
    app.settle();
    require(!app.settings.get().cameraEnabled[1] && app.session.cameraReady(0) && app.audio.attempts == attempts + 2,
            "Unavailable ASIO blocked camera Apply or was opened again");
}

void idleReset()
{
    Project project;
    App app(project);
    const auto old = app.audioFooter();
    const auto before = app.position;
    ++app.resets; // the next BlockStamp carries the driver's reset counter and new buffer
    app.until([&] { return app.position >= before + 2 * 48000; }, "Wait for resumed callbacks");
    app.display();
    const auto banner = app.notice(), footer = app.audioFooter();
    const bool ready = app.view.startButton.isEnabled();
    std::cout << "  reset=1 driver=256 reopenRequired=" << app.audio.requiresDeviceReopen()
              << " start=1->" << ready << " notice=[" << banner << "] footer=[" << old << "]->[" << footer << "]\n";
    const auto guidance = banner.contains(ko("연결")) || banner.contains(ko("설정")) || banner.contains(ko("적용"));
    require((ready && !app.audio.requiresDeviceReopen() && footer.contains("256"))
            || (!ready && guidance && footer != old), "Idle reset left a disabled Start with no reconnect guidance or stale device details");
    if (!ready)
    {
        auto& form = app.openSettings();
        click(form.apply);
        app.settle();
        app.awaitRecordButton();
        require(!app.audio.requiresDeviceReopen() && app.audioFooter().contains(pcm) && app.notice().isEmpty(),
                "Successful reapply did not restore the device and clear the reset notice");
    }
}

void swapCameras()
{
    Project project(true);
    App app(project);
    auto& form = app.openSettings();
    form.tabs.setCurrentTabIndex(1);
    auto& enabled = control<juce::ToggleButton>(form.camera, [](const auto& b) { return b.getButtonText() == ko("캠2 사용"); });
    auto& first = control<juce::ComboBox>(form.camera, [](const auto& b) { return b.getText() == "StreamCam"; });
    auto& second = control<juce::ComboBox>(form.camera, [](const auto& b) { return b.getText() == "C920"; });
    click(enabled);
    select(first, 2);
    click(form.apply);
    app.settle();
    require(!app.settings.get().cameraEnabled[1] && app.settings.get().cameraDeviceIds[0] == c920 && app.session.cameraReady(0),
            "Move C920 to camera 1 while camera 2 is off");
    click(enabled);
    app.display();
    const auto* reason = findControl<juce::Label>(form.camera, [](const auto& l) { return l.getText().contains(ko("같은 카메라")); });
    std::cout << "  cam1=" << first.getText() << " cam2=" << second.getText() << " checked=" << enabled.getToggleState()
              << " selectorEnabled=" << second.isEnabled() << " reason=" << (reason ? reason->getText() : juce::String()) << '\n';
    require(enabled.getToggleState() && second.isEnabled(), "Cannot select a different camera for slot 2");
    require(!second.getSelectedId() && form.camera.read(app.settings.get()).cameraDeviceIds[1].isEmpty(),
            "The old duplicate is still in the editable selection");
    click(form.apply);
    require(!app.session.configuring() && !app.settings.get().cameraEnabled[1], "Applied an incomplete camera pair");
    select(second, 1);
    click(form.apply);
    app.settle();
    require(app.session.cameraReady(1) && app.settings.get().cameraDeviceIds[1] == streamCam, "Apply StreamCam to slot 2");
    auto& firstEnabled = control<juce::ToggleButton>(form.camera, [](const auto& b) { return b.getButtonText() == ko("캠1 사용"); });
    click(firstEnabled);
    select(second, 2);
    click(form.apply);
    app.settle();
    click(firstEnabled);
    require(firstEnabled.getToggleState() && first.isEnabled() && !first.getSelectedId(), "Cannot replace a duplicate in slot 1");
    select(first, 1);
    click(form.apply);
    app.settle();
    require(app.session.cameraReady(0) && app.session.cameraReady(1) && app.settings.get().cameraDeviceIds[0] == streamCam,
            "Cannot apply reassigned camera 1");
}

void editMicrophoneName()
{
    Project project;
    App app(project);
    auto& name = app.name(1);
    const auto now = juce::Time::getCurrentTime();
    static_cast<juce::Component&>(name).mouseDoubleClick({juce::Desktop::getInstance().getMainMouseSource(), {10, 10},
        juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0, &name, &name, now, {10, 10}, now, 2, false});
    auto* editor = name.getCurrentTextEditor();
    require(editor && editor->hasKeyboardFocus(false), "Double-click did not focus the editor");
    editor->insertTextAtCaret("M");
    require(editor->getText() == "M", "Enter first character");
    app.display();
    const bool editing = name.isBeingEdited();
    if (auto* current = name.getCurrentTextEditor())
    {
        current->insertTextAtCaret("ina");
        current->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
    }
    app.settle();
    std::cout << "  focused=1 entered=M editing after refresh=" << editing << " label=[" << name.getText()
              << "] saved=[" << app.settings.get().microphoneNames[0] << "]\n";
    require(editing && app.settings.get().microphoneNames[0] == "Mina" && name.getText() == "Mina",
            "Periodic update discarded the in-progress name");
}

void playOffline()
{
    Project project;
    {
        App connected(project);
        connected.start();
        connected.stop();
        require(connected.take.state() == State::done && wavCount(connected, "mic01"), "Record playable media");
    }
    App app(project, true);
    require(!app.session.deviceInfo().sampleRate && app.doc.getProject().activeTimelineEnd() > 0, "Open recording without ASIO");
    click(app.view.timelineTab);
    app.display();
    auto& bar = app.timeline.transport;
    click(bar.beginning);
    app.display();
    require(app.session.playhead() == 0, "Beginning did not seek to zero");
    const bool enabled = bar.play.isEnabled();
    if (enabled) click(bar.play);
    const auto start = IoHealth::now();
    app.until([&] { return IoHealth::now() - start >= 1500; }, "Observe offline playback");
    const auto playing = app.session.playing();
    std::cout << "  offline: playEnabled=" << enabled << "->" << bar.play.isEnabled()
              << " playing=" << playing << " playback=" << app.session.showingPlayback()
              << " head=0->" << app.session.playhead();
    click(bar.stop);
    app.display();
    std::cout << " after Stop playEnabled=" << bar.play.isEnabled() << '\n';
    require(!playing, "Offline playback request remained active");
}

void dirtyAfterStop()
{
    Project project;
    App app(project);
    app.start();
    app.stop();
    const auto before = app.status();
    require(app.take.state() == State::done && !app.doc.isDirty() && before.contains(ko("완료")), "Expected saved, completed recording");
    app.marker();
    const auto after = app.status();
    std::cout << "  marker=1 dirty=" << app.doc.isDirty() << " document=[" << app.doc.getStatusText()
              << "] status=[" << before << "]->[" << after << "]\n";
    require(after.contains(app.doc.getStatusText()), "Status does not show the unsaved edit");
}
void rearmAfterSilentTake()
{
    Project project;
    App app(project);
    const auto arm = [&](unsigned slot)
    {
        click(control<juce::ToggleButton>(*app.name(slot).getParentComponent(),
            [](const auto& b) { return b.getButtonText() == ko("녹음"); }));
        app.settle();
    };
    arm(1); arm(2);
    app.start();
    require(app.notice().contains(ko("녹음 중인 마이크가 없습니다")), "Silent take warning missing");
    app.stop();
    require(app.take.state() == State::done, "Complete a camera-only recording");
    click(app.view.recordTab);
    app.settle();
    arm(1);
    require(!app.notice().contains(ko("녹음 중인 마이크가 없습니다")), "Completed take hid the current microphone selection");
}
}

int runAudit1213T6vTests()
{
    using namespace auditT6v::gocue::recorder;
    juce::ScopedJuceInitialiser_GUI gui;
    recorder_test::Suite tests;
    tests.test("audit1213 T6v-1: retry preserves marker and undo", retryEdits);
    tests.test("audit1213 T6v-2: buffer edit keeps mic 2 armed", micWhileSettingsOpen);
    tests.test("audit1213 T6v-3: REC only on recorded cameras", missingCameraBadge);
    tests.test("Cam1 signal loss overrides and restores the missing cam2 notice", [] { liveInputWarning(false); });
    tests.test("Cam1 signal loss overrides and restores the cam2 disconnect error", [] { liveInputWarning(true); });
    tests.test("audit1213 T6v-5: Apply retries released ASIO", reconnectAfterBusy);
    tests.test("audit1213 T6v-6: idle reset updates device status", idleReset);
    tests.test("audit1213 T6v-8: reassign disabled camera", swapCameras);
    tests.test("audit1213 T6v-9: edit mic name across refresh", editMicrophoneName);
    tests.test("audit1213 T6v-10: offline Play stays stopped", playOffline);
    tests.test("audit1213 T6v-12: show unsaved edit after Done", dirtyAfterStop);
    tests.test("Swap either stereo output and keep mic 2 disarmed", swapOutputs);
    tests.test("Apply each device tab while the other device is missing", applyWithOtherDeviceMissing);
    tests.test("Rearm after a camera-only take", rearmAfterSilentTake);
    return tests.result("audit1213-t6v");
}
