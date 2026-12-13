#include <juce_gui_extra/juce_gui_extra.h>
#include "TestSupport.h"
#include "StabilityTestAccess.h"
#include "LifecycleFixtures.h"
#include "ui/ExportDialog.h"
#include "ui/MarkerColourSwatches.h"
#include <windows.h>

namespace recorder_test
{
void connectAuditDevices(gocue::recorder::RecorderSession&, gocue::recorder::UserSettings&);
}

namespace
{
using namespace gocue::recorder;
using recorder_test::require;
using Access = StabilityTestAccess;
using State = TakeController::State;
constexpr int rate = 48000, block = 480;

void check(const juce::Result& r) { require(r.wasOk(), r.getErrorMessage().toRawUTF8()); }

// Let the application's timers collect completions, refresh the UI and advance
// shutdown. A worker that merely finished in the background is still pending.
template<class F> void until(F condition, int ms = 60000)
{
    lifecycleFixture::until([&]
    {
        MSG msg{};
        for (int i = 0; i < 100 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return condition();
    }, ms);
}

void runUiFor(int ms)
{
    const auto end = IoHealth::now() + ms;
    until([&] { return IoHealth::now() >= end; });
}

void click(juce::Button& b)
{
    require(b.isShowing() && b.isEnabled() && b.onClick, ("Unavailable button: " + b.getButtonText()).toRawUTF8());
    b.onClick();
}

juce::TextButton& button(juce::Component& parent, const char* text)
{
    for (auto* c : parent.getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*>(c); b && b->getButtonText() == ko(text)) return *b;
    throw std::runtime_error(text);
}

// Observe the real host's async operations and the modal callback's result.
bool filePending(MainComponent&);
bool retryReady(MainComponent&);
juce::String banner(MainComponent&);
RecordView& controls(MainComponent&);
ExportDialog& exportForm(MainComponent&);
ExportController& exporter(ExportDialog&);
const std::vector<Marker>& confirmed(RecorderSession&);
void enterRange(TimelineView&, Sample, Sample);

template<auto Work, auto Commit, auto Retry, auto Banner, auto Record, auto Form, auto Controller,
         auto Markers, auto Start, auto End, auto Select>
struct FixtureAccess
{
    friend bool filePending(MainComponent& m) { return (m.*Work).valid(); }
    friend bool retryReady(MainComponent& m)
    {
        return m.*Commit && !filePending(m) && (m.*Retry).isShowing()
            && (m.*Retry).getButtonText() == ko("저장 재시도");
    }
    friend juce::String banner(MainComponent& m) { return m.*Banner; }
    friend RecordView& controls(MainComponent& m) { return m.*Record; }
    friend ExportDialog& exportForm(MainComponent& m) { return *(m.*Form); }
    friend ExportController& exporter(ExportDialog& d) { return d.*Controller; }
    friend const std::vector<Marker>& confirmed(RecorderSession& s) { return s.*Markers; }
    friend void enterRange(TimelineView& v, Sample from, Sample to)
    {
        (v.*Start).setText(juce::String(from));
        (v.*End).setText(juce::String(to));
        click(v.*Select);
    }
};
template struct FixtureAccess<&MainComponent::fileWork, &MainComponent::closeCommitRequested, &MainComponent::retryButton,
    &MainComponent::banner, &MainComponent::recordView, &MainComponent::exportDialog, &ExportDialog::controller,
    &RecorderSession::recordedMarkers, &TimelineView::rangeStart, &TimelineView::rangeEnd, &TimelineView::rangeButton>;

juce::File primary(const juce::File& root) { return root.getChildFile("project/project.recorder"); }

RecorderProject disk(const juce::File& file)
{
    RecorderProject p;
    check(RecorderSerializer::readCheckpoint(file, p, nullptr, false)); // never silently substitute .bak
    return p;
}

juce::String names(const RecorderProject& p)
{
    juce::StringArray result;
    for (const auto& m : p.markers) result.add(m.name);
    return result.joinIntoString(",");
}

// Use the CPU H.264 source from CrashFixtures. LifecycleFixtures::Camera
// emits all frames at finish(), which never runs on power loss. Here the
// reference worker's 48 kHz packet timestamps pace the same source live.
class Camera final : public ITakeVideoStream
{
public:
    void prepare(const juce::File& file, NvencProfile profile, Rational, const AVCodecContext&) override
    { writer = std::make_unique<crashFixture::Camera>(file, nullptr, recovery::Hook{}, profile.displayRotation); }
    void startAt(ClockMapping, Sample, unsigned, std::function<Sample()>) override {}
    void offer(const VideoSurface&) noexcept override {}
    void audioPacket(const AVPacket& packet) override
    {
        while (writer->samples() + rate / 30 <= packet.pts + packet.duration)
            writer->frame();
    }
    bool ready() const noexcept override { return true; }
    void sourceFailed(Sample n) noexcept override { lost = true; end = n; }
    void endAt(Sample n) noexcept override { if (!lost) end = n; }
    void audioDone() noexcept override {}
    void finish() override
    {
        if (!writer) return;
        while (writer->samples() < end) writer->frame();
        writer->finish();
        writer.reset();
    }
    bool failed() const noexcept override { return lost; }
    Sample availableSamples() const noexcept override { return end; }
    bool thumbnailReady() const noexcept override { return false; }
    juce::var report() const override { return {}; }
private:
    std::unique_ptr<crashFixture::Camera> writer;
    std::atomic<Sample> end{0};
    std::atomic<bool> lost{false};
};

struct App
{
    RecorderDocument doc;
    RecorderSettings settings;
    MainComponent main;
    RecorderSession& session = Access::session(main);
    RecordView& record = controls(main);
    TimelineView& view = Access::timeline(main);

    explicit App(const juce::File& root, bool reopen = false)
        : settings(root.getChildFile("prefs")), main(doc, settings, [] { return std::make_unique<Camera>(); })
    {
        const auto file = primary(root);
        check(settings.load());
        main.setSize(1800, 980);
        main.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        main.setVisible(true);
        main.initialiseProject(reopen ? file : juce::File(), false, false);
        if (!reopen) main.createProject("T2v", file.getParentDirectory(), 30);
        settle();
        require(doc.getFile() == file, ("Project not adopted: " + banner(main)).toRawUTF8());
    }

    void settle()
    {
        until([&] { return !filePending(main) && !session.busy(); }, 180000);
    }

    void marker(const juce::String& name, const juce::String& colour = "#e0443a")
    {
        const bool live = session.recording();
        const auto count = live ? confirmed(session).size() : doc.getProject().markers.size();
        click(record.markerButton);
        auto* prompt = dynamic_cast<juce::AlertWindow*>(juce::Component::getCurrentlyModalComponent());
        require(prompt && prompt->getTextEditor("markerName"), "Marker prompt missing");
        auto* editor = prompt->getTextEditor("markerName");
        editor->setText(name);
        auto* colours = dynamic_cast<MarkerColourSwatches*>(prompt->getCustomComponent(0));
        require(colours != nullptr, "Marker palette missing");
        auto* swatch = dynamic_cast<juce::Button*>(colours->findChildWithID(colour));
        require(swatch != nullptr, "Requested marker colour missing");
        click(*swatch);
        editor->grabKeyboardFocus();
        require(editor->getPeer()->handleKeyPress(juce::KeyPress::returnKey, 0), "Enter did not confirm marker");
        until([&] { return juce::Component::getCurrentlyModalComponent() == nullptr; });
        const auto& list = live ? confirmed(session) : doc.getProject().markers;
        require(list.size() == count + 1 && std::any_of(list.begin(), list.end(), [&](const Marker& m)
        { return m.name == name && m.colour == colour; }), "Marker was not confirmed");
    }

    bool ctrlS()
    {
        require(main.routeShortcut(juce::KeyPress('S', juce::ModifierKeys::ctrlModifier, 0), &main),
                "Main window did not handle Ctrl+S");
        return filePending(main);
    }

    void save()
    {
        require(ctrlS(), "Expected the normal save worker to start");
        settle();
        require(!doc.isDirty(), doc.getError().toRawUTF8());
    }
};

juce::String editRecoveredProject(const juce::File& root, const juce::String& expected)
{
    const auto file = primary(root);
    App a(root, true);
    const auto restored = names(a.doc.getProject());
    require(restored == expected && a.doc.getRecoveryMessage().isNotEmpty(),
            ("Wrong backup recovery: [" + restored + "] expected [" + expected + "]").toRawUTF8());
    a.marker("after-recovery");
    const auto edit = names(a.doc.getProject());
    const bool submitted = a.ctrlS();
    a.settle();
    const auto saveError = a.doc.getError();
    const bool dirty = a.doc.isDirty();
    bool closed = false;
    a.main.requestClose([&] { closed = true; });
    until([&] { return closed || retryReady(a.main); });
    const auto closeError = a.doc.getError();
    const bool retried = !closed;
    if (retried)
    {
        click(button(a.main, "저장 재시도"));
        until([&] { return closed || retryReady(a.main); });
    }
    RecorderProject written;
    const bool valid = RecorderSerializer::readCheckpoint(file, written, nullptr, false).wasOk();
    std::cout << "  backup=base Ctrl+S submitted=" << submitted << " dirty=" << dirty << " error=" << saveError
              << "\n  close=" << closeError << " retried=" << retried << " retry error=" << a.doc.getError()
              << " retry visible=" << retryReady(a.main) << " closed=" << closed << " primary valid=" << valid
              << " document=[" << edit << "]\n";
    require(submitted && !dirty && closed, "Recovered edits must save and allow a normal close");
    return edit;
}

void backupSave()
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile(), file = primary(root);
    {
        App a(root);
        a.marker("base");
        a.save();
        a.marker("newer");
        a.save();
    }
    const auto backup = file.getSiblingFile("project.recorder.bak");
    require(names(disk(backup)) == "base" && disk(file).markers.size() == 2, "Wrong backup fixture");
    require(file.replaceWithText(file.loadFileAsString().substring(0, 32)), "Could not truncate the primary");
    const auto damaged = file.loadFileAsString();
    // The backup's journal now contains the later confirmed marker as well.
    const auto expected = editRecoveredProject(root, "base,newer");
    require(file.loadFileAsString() == damaged, "Damaged primary must be preserved");
    App reopened(root, true);
    require(names(reopened.doc.getProject()) == expected, "Reopen must include edits saved after recovery");
}

void legacyBackupSave(bool missing)
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile(), file = primary(root);
    // Projects saved before the app attached an edit journal have only a .bak.
    RecorderDocument old;
    check(old.saveCheckpoint(file));
    Marker m; m.name = "base"; check(old.addMarker(m)); check(old.saveCheckpoint(file));
    Marker newer; newer.name = "newer"; check(old.addMarker(newer)); check(old.saveCheckpoint(file));
    const auto backup = file.getSiblingFile("project.recorder.bak");
    CheckpointInfo prior;
    RecorderProject saved;
    check(RecorderSerializer::readCheckpoint(backup, saved, &prior, false));
    require(prior.generation > 1 && names(saved) == "base", "Expected a multi-generation backup");
    if (missing) require(file.deleteFile(), "Could not remove disposable primary");
    else require(file.replaceWithText("truncated"), "Could not damage disposable primary");
    const auto expected = editRecoveredProject(root, "base");
    App reopened(root, true);
    require(names(reopened.doc.getProject()) == expected && reopened.doc.checkpointInfo().generation > prior.generation,
            "New save must supersede the older backup");
    if (!missing) require(file.loadFileAsString() == "truncated", "Overwrote damaged primary");
}

void copiedProject()
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile(), file = primary(root);
    App a(root);
    const auto draft = file.getSiblingFile(ko("초안.recorder"));
    require(file.copyFileTo(draft), "Cannot copy project");
    a.marker("original-only");
    a.save();
    require(names(disk(file)) == "original-only" && disk(draft).markers.empty(), "Files did not diverge");
    a.main.openProject(draft); // file chooser completion
    a.settle();
    if (a.doc.getFile() != draft)
    {
        std::cout << "  open rejected: " << banner(a.main) << '\n';
        require(a.doc.getFile() == file && banner(a.main).isNotEmpty() && disk(draft).markers.empty(),
                "An unsupported file must be rejected before replacing the document");
        return;
    }
    const auto opened = names(a.doc.getProject());
    a.marker("draft-only");
    a.save();
    const auto saved = names(disk(draft)), original = names(disk(file));
    std::cout << "  " << draft.getFileName() << " before=[] opened=[" << opened << "] saved=[" << saved
              << "] original=[" << original << "]\n";
    require(opened.isEmpty() && saved == "draft-only" && original == "original-only",
            "The selected draft must retain its own edits independently of project.recorder");
}

struct Live
{
    App& app;
    TakeController& take;
    std::atomic<bool> done{false};
    std::thread microphone;

    explicit Live(App& a) : app(a), take(a.session.takeController())
    {
        auto& audio = a.session.audioEngine();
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
        recorder_test::connectAuditDevices(a.session, s);
        check(a.settings.set(s));
        microphone = std::thread([this, &audio]
        {
            std::array<std::uint8_t, block * 3> pcm{};
            std::array<float, block> input{}, left{}, right{};
            NativeInputView native{pcm.data(), 0, 0, nativeFormatForAsio(17)};
            const float* inputs[]{input.data()};
            float* outputs[]{left.data(), right.data()};
            const auto epoch = qpcNow();
            const auto wall = std::chrono::steady_clock::now();
            for (Sample at = 0; !done; at += block)
            {
                std::this_thread::sleep_until(wall + std::chrono::microseconds(at * 1000000 / rate));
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
            }
        });
    }
    ~Live() { done = true; microphone.join(); }

    void start()
    {
        until([&] { return app.session.readyToRecord() && app.record.startButton.isEnabled(); });
        require(!app.view.isShowing(), "Expected the recording tab");
        click(app.record.startButton);
        require(take.state() == State::preparing, "Record did not enter preparation");
    }

    void reach(int seconds, int reserve = 0)
    {
        until([&]
        {
            if (!app.session.recording())
                throw std::runtime_error(("Recording ended early: " + take.statusText() + " " + take.warning()
                                         + " " + take.error() + " " + app.session.error).toStdString());
            return take.state() == State::recording && app.session.elapsed() >= seconds * rate - reserve;
        }, (seconds + 30) * 1000);
    }

    void minute()
    {
        start();
        reach(60, block); // Stop reserves the next buffer.
        click(app.record.stopButton);
        until([&]
        {
            if (take.state() == State::partialFailure)
                throw std::runtime_error(("Partial take: " + take.warning() + " " + take.error() + " " + app.session.error).toStdString());
            return take.state() == State::done && !app.session.busy() && app.view.isShowing()
                && !app.view.edits.isLocked() && app.session.showingPlayback();
        });
        require(app.doc.getProject().activeTimelineEnd() >= 60 * rate && !app.doc.isDirty(),
                "First take was not placed and saved");
    }
};

void exportSave()
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile(), file = primary(root);
    App a(root);
    Live live(a);
    live.minute();
    auto& form = exportForm(a.main);
    auto& controller = exporter(form);
    until([&] { return a.record.exportButton.isEnabled(); });
    click(a.record.exportButton);
    auto& finalTab = button(form, "최종본 뽑기");
    require(finalTab.isShowing() && finalTab.isEnabled(), "Final export unavailable");
    finalTab.setToggleState(true, juce::sendNotificationSync);
    const auto exportRevision = a.doc.getProject().editRevision;
    const auto start = IoHealth::now();
    click(button(form, "내보내기"));
    a.main.toFront(true);
    a.main.grabKeyboardFocus();
    runUiFor(1500);
    require(controller.status().state == ExportController::State::running, "Export not running before edit");
    a.marker("during-export");
    require(controller.busy() && a.doc.isDirty() && !filePending(a.main), "Expected an edit while exporting");
    const auto before = banner(a.main);
    const bool submitted = a.ctrlS();
    // Automatic journal checkpoints do not submit the host's file worker.
    require(submitted, "Ctrl+S must start a save while the export is running");
    const auto after = banner(a.main);
    until([&] { return !filePending(a.main); });
    require(!a.doc.isDirty() && a.doc.getError().isEmpty() && names(disk(file)) == "during-export",
            "The requested save must commit the current document");
    until([&] { return !controller.busy() && !a.session.busy(); }, 180000);
    const auto result = controller.status();
    require(result.state == ExportController::State::completed, result.error.toRawUTF8());
    require(result.editRevision == exportRevision && result.editRevision < a.doc.getProject().editRevision,
            "The running export must keep its original revision");
    require(result.outputDirectory.isAChildOf(root) && result.outputDirectory.getChildFile("final.mp4").existsAsFile(),
            "Final MP4 not published in the disposable project");
    const auto duration = IoHealth::now() - start;
    runUiFor(2000);
    a.settle();
    const auto saved = disk(file);
    std::cout << "  final.mp4 completed in " << duration << " ms; Ctrl+S submitted=" << submitted
              << " banner changed=" << (before != after) << " document=[" << names(a.doc.getProject())
              << "] disk=[" << names(saved) << "] state=" << a.doc.getStatusText() << '\n';
    // Observe the result before normal host destruction saves a dirty project.
    require(!a.doc.isDirty() && names(saved) == "during-export",
            "Ctrl+S must persist the edit by export completion");
}

juce::String markerRecord(const Marker& m)
{
    return m.markerId + " " + juce::String(m.sample) + " " + m.name + " " + m.colour;
}

void markDuringTake(App& a, Live& live, juce::StringArray& observations)
{
    auto settings = a.settings.get();
    settings.cameraRotation[0] = 90;
    a.session.setCameraRotation(settings);
    live.start();
    live.reach(3);
    a.marker("intro", "#e0443a");
    live.reach(10);
    a.marker("chorus", "#4ec27a");
    for (const auto& m : confirmed(a.session)) observations.add(markerRecord(m));
    require(observations.size() == 2, "Expected two accepted live markers");
    live.reach(131); // over two more minutes before power loss
}

void deleteTail(App& a, Live& live, juce::StringArray& observations)
{
    live.minute();
    const auto end = a.doc.getProject().activeTimelineEnd();
    // Include the last frame even when Stop lands between two frame boundaries.
    constexpr Sample frame = rate / 30;
    const auto untilFrame = (end + frame - 1) / frame * frame;
    enterRange(a.view, 30 * rate, untilFrame);
    const auto range = a.view.edits.selectedRange();
    require(range && range->start == 30 * rate && range->start + range->length == untilFrame, "Tail range not selected");
    Access::menu(a.view);
    auto* menu = juce::Component::getCurrentlyModalComponent();
    require(menu != nullptr, "Edit menu missing");
    juce::AccessibilityHandler* ripple = nullptr;
    juce::AccessibilityHandler* remove = nullptr;
    juce::StringArray items;
    for (auto* item : menu->getChildren())
        if (auto* handler = item->getAccessibilityHandler())
        {
            const auto title = handler->getTitle();
            if (title.isNotEmpty()) items.add(title);
            if (title.startsWith(ko("구간 삭제하고 당기기"))) ripple = handler;
            if (title == ko("삭제 (Delete)")) remove = handler;
        }
    // At the end there is nothing to pull left. Either menu command must
    // leave the same 30-second timeline before and after the interruption.
    observations.add(ripple ? "ripple" : "Delete");
    observations.add(items.joinIntoString(" / "));
    auto* chosen = ripple ? ripple : remove;
    const auto revision = a.doc.getProject().editRevision;
    require(chosen && chosen->getActions().invoke(juce::AccessibilityActionType::press), "Edit command unavailable");
    until([&] { return a.doc.getProject().editRevision > revision && !a.session.busy(); });
    require(a.doc.getProject().activeTimelineEnd() == 30 * rate,
            ("Unexpected edited end " + juce::String(a.doc.getProject().activeTimelineEnd())
             + " after deleting from 30 s to " + juce::String(untilFrame)).toRawUTF8());
    runUiFor(11000);
    require(disk(a.doc.getFile()).activeTimelineEnd() == 30 * rate, "Automatic checkpoint missed the deletion before Record");
    click(a.record.recordTab);
    live.start();
    live.reach(10);
    require(live.take.placementSample() == 30 * rate, "The record tab did not begin at the edited end");
    observations.add(juce::String(end));
    observations.add(juce::String(disk(a.doc.getFile()).activeTimelineEnd()));
}

// The parent owns the disposable directory. No MainComponent destructor,
// normal stop or explicit project save can run at the interruption point.
constexpr auto childVariable = L"RECORDER_AUDIT1213_T2V_CHILD";
constexpr DWORD interrupted = 0xdead;

int captureChild(const juce::File& root)
{
    try
    {
        App a(root);
        Live live(a);
        juce::StringArray lines;
        if (root.getFileName() == "markers") markDuringTake(a, live, lines);
        else deleteTail(a, live, lines);
        require(live.take.state() == State::recording, "Interruption must occur during recording");
        lines.add(juce::String(a.session.elapsed()));
        require(root.getChildFile("observed.txt").replaceWithText(lines.joinIntoString("\n")), "Observation write failed");
        TerminateProcess(GetCurrentProcess(), interrupted);
    }
    catch (const std::exception& e)
    {
        root.getChildFile("error.txt").replaceWithText(juce::String::fromUTF8(e.what()));
    }
    return 1;
}

juce::StringArray interrupt(const juce::File& root)
{
    check(root.createDirectory());
    const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName();
    const auto args = exe.quoted() + " --suite audit1213-t2v";
    std::wstring command(args.toWideCharPointer());
    wchar_t name[256]{};
    DWORD used = 0;
    require(GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name, sizeof(name), &used),
            "Cannot identify the harness desktop");
    std::wstring desktop = std::wstring(L"WinSta0\\") + name;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.lpDesktop = desktop.data();
    PROCESS_INFORMATION child{};
    const auto path = root.getFullPathName();
    require(SetEnvironmentVariableW(childVariable, path.toWideCharPointer()), "Cannot set child workspace");
    const bool started = CreateProcessW(exe.toWideCharPointer(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                        nullptr, path.toWideCharPointer(), &startup, &child) != FALSE;
    SetEnvironmentVariableW(childVariable, nullptr);
    require(started, "Cannot start recording subprocess");
    CloseHandle(child.hThread);
    std::cout << "  " << root.getFileName() << " recording pid=" << child.dwProcessId
              << " desktop=" << juce::String(name) << '\n';
    const auto wait = WaitForSingleObject(child.hProcess, 240000);
    if (wait != WAIT_OBJECT_0)
    {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 10000);
    }
    DWORD code = 0;
    GetExitCodeProcess(child.hProcess, &code);
    CloseHandle(child.hProcess);
    require(wait == WAIT_OBJECT_0, "Recording subprocess timed out");
    require(code == interrupted, ("Recording child failed (" + juce::String(int(code)) + "): "
            + root.getChildFile("error.txt").loadFileAsString()).toRawUTF8());
    const auto lines = juce::StringArray::fromLines(root.getChildFile("observed.txt").loadFileAsString());
    std::cout << "  interrupted at " << lines[lines.size() - 1] << " samples (48 kHz)\n";
    return lines;
}

void tailRecovery()
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile().getChildFile("tail");
    const auto observed = interrupt(root);
    require(observed.size() == 5, "Missing edit observation");
    std::cout << "  edit menu: " << observed[1] << "\n  " << observed[0]
              << " first end=" << observed[2] << " edited end=" << 30 * rate << " on disk=" << observed[3] << '\n';
    App app(root, true);
    const auto& p = app.doc.getProject();
    require(p.media->takes.size() == 2, "Interrupted take was not recovered");
    const auto& first = p.media->takes.front();
    const auto& second = p.media->takes.back();
    const auto end = second.placementSample + second.logicalLength;
    require(second.placementSample == 30 * rate && second.logicalLength > 0, "Wrong recovered take placement");
    unsigned trailing = 0;
    for (const auto& track : p.tracks)
        for (const auto& clip : track.clips.items())
        {
            if (!p.isActive(clip)) continue;
            const bool old = clip.assetId == first.cam1AssetId
                || std::find(first.microphoneAssetIds.begin(), first.microphoneAssetIds.end(), clip.assetId) != first.microphoneAssetIds.end();
            if (old && clip.timelineEnd() > end) ++trailing;
            std::cout << "  " << (track.kind == TrackKind::cam1 ? "cam1" : "mic") << " take=" << (old ? 1 : 2)
                      << " [" << clip.timelineStartSample << "," << clip.timelineEnd() << ")\n";
        }
    std::cout << "  expected end=" << end << " recovered end=" << p.activeTimelineEnd() << " trailing clips=" << trailing << '\n';
    require(trailing == 0 && p.activeTimelineEnd() == end, "Deleted tail returned after recovery");
}

void liveMarkerRecovery()
{
    juce::TemporaryFile scratch;
    const auto root = scratch.getFile().getChildFile("markers");
    const auto observed = interrupt(root);
    require(observed.size() == 3, "Missing marker observations");
    App a(root, true);
    const auto& p = a.doc.getProject();
    require(p.media->takes.size() == 1 && p.media->assets.size() == 2, "Expected one recovered camera and microphone");
    const auto& take = p.media->takes.front();
    require(take.cam1AssetId.isNotEmpty() && take.microphoneAssetIds.size() == 1, "Recovered inputs missing");
    const auto camera = a.doc.getFile().getParentDirectory().getChildFile(p.media->findAsset(take.cam1AssetId)->relativePath);
    require(MediaIndex().openVideo(camera, rate)->rotation == 90, "Interrupted recording lost cam1 rotation");
    for (const auto& asset : p.media->assets)
    {
        std::cout << "  " << (asset.kind == AssetKind::camera ? "cam1" : "mic") << " available";
        for (const auto r : asset.availableRanges) std::cout << " [" << r.start << "," << r.start + r.length << ")";
        std::cout << '\n';
        for (int i = 0; i < 2; ++i)
        {
            const auto at = juce::StringArray::fromTokens(observed[i], " ", "")[1].getLargeIntValue();
            require(std::any_of(asset.availableRanges.begin(), asset.availableRanges.end(), [at](SampleRange r)
            { return r.start <= at && at < r.start + r.length; }), "Marker outside recovered media");
        }
    }
    std::cout << "  confirmed=" << observed[0] << " / " << observed[1] << " recovered count=" << p.markers.size() << '\n';
    require(p.markers.size() == 2 && markerRecord(p.markers[0]) == observed[0] && markerRecord(p.markers[1]) == observed[1],
            "Confirmed markers must survive at their original samples with their names and colours");
}
}

int runAudit1213T2vTests()
{
    juce::ScopedJuceInitialiser_GUI gui;
    const auto child = juce::SystemStats::getEnvironmentVariable("RECORDER_AUDIT1213_T2V_CHILD", {});
    if (child.isNotEmpty())
    {
        const auto root = juce::File::getCurrentWorkingDirectory();
        require(root.getFullPathName() == child && (root.getFileName() == "markers" || root.getFileName() == "tail"),
                "Unexpected recording workspace");
        return captureChild(root);
    }
    recorder_test::Suite suite;
    suite.test("audit1213 T2v-2: save and close after backup recovery", backupSave);
    suite.test("Save after backup recovery without an edit journal", [] { legacyBackupSave(false); });
    suite.test("Save after loss of the primary with a later-generation backup", [] { legacyBackupSave(true); });
    suite.test("audit1213 T2v-4: open and save the selected draft", copiedProject);
    suite.test("audit1213 T2v-1: recover after ripple deleting the last 30 seconds", tailRecovery);
    suite.test("audit1213 T2v-6: recover confirmed live markers", liveMarkerRecovery);
    suite.test("audit1213 T2v-8: save a marker during final export", exportSave);
    return suite.result("audit1213-t2v");
}
