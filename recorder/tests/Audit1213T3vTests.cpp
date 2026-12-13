#include <juce_gui_extra/juce_gui_extra.h>
#include "TestSupport.h"
#include "StabilityTestAccess.h"
#include "LifecycleFixtures.h"
#include "ui/ExportDialog.h"
#include "export/WavExportWriter.h"
#include <algorithm>
#include <cmath>
#include <type_traits>

// The live device slot and capture state are defined out of line. Use their
// actual definitions from RecorderCore (a static library), without starting
// Media Foundation or changing the session's record/placement code.
#include "../src/capture/MfCameraCapture.cpp"
#include "../src/app/RecorderSession.cpp"

namespace
{
using namespace gocue::recorder;
using recorder_test::require;
using Access = StabilityTestAccess;
using State = TakeController::State;
constexpr int rate = 48000, block = 480;
constexpr int body = 48;
constexpr Sample sec(int n) { return Sample(n) * rate; }

// Explicit instantiation keeps test access local to this file. No changes
// to product headers or alternate definitions of the other suites' friends.
void connectDevices(RecorderSession&, UserSettings&);
void releasePreview(RecorderSession&, unsigned);
TransportSnapshot transportState(RecorderSession&);
ExportDialog& exportDialog(MainComponent&);
ExportController& exportController(ExportDialog&);
juce::Component& editToolbar(TimelineView&);
void chooseMarkerFile(MarkerPanel&, const juce::File&);

template<auto Cameras, auto Capture, auto Device, auto Settings, auto Playback,
         auto Dialog, auto Controller, auto Picker, auto Toolbar>
struct FixtureAccess
{
    friend void connectDevices(RecorderSession& session, UserSettings& s)
    {
        // Only simulate the external camera's ready state. Never call
        // MfCameraCapture::start. LifecycleFixtures supplies the video stream.
        auto& cam = (session.*Cameras)[0];
        cam = std::make_unique<std::remove_reference_t<decltype(*cam)>>();
        cam->mode.width = 1920;
        cam->mode.height = 1080;
        cam->mode.fps = {30, 1};
        cam->telemetry = std::make_shared<CaptureTelemetry>(cam->mode.fps);
        cam->pool = std::make_shared<VideoSurfacePool>(1920, 1080);
        cam->capture = std::make_unique<MfCameraCapture>(cam->telemetry, *cam->pool);
        ((*cam->capture).*Capture)->done = false;
        s.cameraDeviceIds[0] = "synthetic-cam1";
        s.cameraModes[0] = cam->mode.text();
        session.*Device = session.audioEngine().deviceInfo();
        session.*Settings = s;
    }
    friend void releasePreview(RecorderSession& session, unsigned slot)
    { if (auto& cam = (session.*Cameras)[slot]) cam->presenter.reset(); }
    friend TransportSnapshot transportState(RecorderSession& session) { return (session.*Playback)->transport.snapshot(); }
    friend ExportDialog& exportDialog(MainComponent& main) { return *(main.*Dialog); }
    friend ExportController& exportController(ExportDialog& dialog) { return dialog.*Controller; }
    friend juce::Component& editToolbar(TimelineView& view) { return view.*Toolbar; }
    friend void chooseMarkerFile(MarkerPanel& panel, const juce::File& file)
    { panel.*Picker = [file] { return file; }; }
};
template struct FixtureAccess<&RecorderSession::cameras, &MfCameraCapture::state,
    &RecorderSession::device, &RecorderSession::current, &RecorderSession::playback,
    &MainComponent::exportDialog, &ExportDialog::controller, &MarkerPanel::chooseExportFileForTesting, &TimelineView::toolbar>;

void check(const juce::Result& result)
{
    require(result.wasOk(), result.getErrorMessage().toRawUTF8());
}

void pump()
{
    MSG m{};
    for (int i = 0; i < 100 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); ++i)
    {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

template<class T, class Match> T& child(juce::Component& parent, Match match)
{
    for (auto* c : parent.getChildren())
        if (auto* item = dynamic_cast<T*>(c); item && match(*item)) return *item;
    throw std::runtime_error("UI control missing");
}

void click(juce::Button& button)
{
    require(button.isShowing() && button.isEnabled() && button.onClick, "UI button unavailable");
    button.onClick();
}

struct App
{
    juce::TemporaryFile scratch;
    const juce::File root = scratch.getFile();
    lifecycleFixture::Faults faults; // never armed
    RecorderDocument doc;
    RecorderSettings settings{root};
    MainComponent main{doc, settings, [this] { return std::make_unique<lifecycleFixture::Camera>(faults); }};
    RecorderSession& session = Access::session(main);
    RecorderAudioEngine& audio = session.audioEngine();
    TakeController& take = session.takeController();
    TimelineView& view = Access::timeline(main);
    RecordView& controls = child<RecordView>(main, [](auto&) { return true; });
    std::array<float, block> left{}, right{}, input{};
    std::array<std::uint8_t, block * 3> pcm{};
    const std::int64_t epoch = qpcNow();
    Sample position = 0;
    int blocksPerTick = 5;

    App()
    {
        check(root.createDirectory());
        doc.newProject("T3v", rate, {30, 1});
        check(doc.saveCheckpoint(root.getChildFile("project.recorder")));
        // Continuous 200 Hz tone with nonzero samples on both cut edges.
        for (int i = 0; i < block; ++i)
        {
            const int value = int(2097152 * std::cos(juce::MathConstants<double>::twoPi * 200 * i / rate));
            WavTrackWriter::packPcm24(value, pcm.data() + 3 * i);
            input[i] = float(value) / 8388608.0f;
        }
        UserSettings s;
        s.physicalInputs = {0};
        s.output.left = 0;
        s.output.right = 1;
        check(audio.setInputMap({0, -1, -1, -1, -1, -1, -1, -1}));
        check(audio.setOutputMap(s.output));
        check(audio.openSynthetic(rate, block, 1, 2));
        check(audio.arm(0, true));
        s.asioDeviceId = audio.deviceInfo().name;
        s.bufferSize = block;
        connectDevices(session, s);
        check(settings.set(s));
        for (int i = 0; i < 4; ++i) feed();
        lifecycleFixture::until([&] { return audio.clockReady(); });

        main.setSize(1526, 900); // 1000 timeline pixels over 20 s, integral x at each second
        main.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        main.setVisible(true);
        Access::refresh(main);
    }

    void feed()
    {
        NativeInputView native{pcm.data(), 0, 0, nativeFormatForAsio(17)};
        const float* inputs[]{input.data()};
        float* outputs[]{left.data(), right.data()};
        BlockStamp stamp{};
        stamp.flags = samplePositionValid | latenciesValid;
        stamp.sequence = std::uint64_t(position / block);
        stamp.samplePosition = position;
        stamp.callbackQpc = epoch + position * qpcFrequency() / rate;
        stamp.sampleRate = rate;
        stamp.numSamples = block;
        audio.processBlock(stamp, &native, 1, inputs, outputs, 2);
        position += block;
    }

    void tick()
    {
        session.tick();
        require(take.state() != State::partialFailure, take.error().toRawUTF8());
        require(session.error.isEmpty(), session.error.toRawUTF8());
    }

    void shortcut(int code)
    {
        require(main.routeShortcut(juce::KeyPress(code), &main), "Shortcut not handled");
    }

    void start()
    {
        require(controls.startButton.isEnabled() && session.readyToRecord(), "Record button unavailable");
        shortcut(juce::KeyPress::F9Key);
        require(take.state() == State::preparing, "F9 did not start preparation");
        lifecycleFixture::until([&] { tick(); return audio.startCommitted() && take.state() == State::armed; });
        lifecycleFixture::until([&] { feed(); tick(); return take.state() == State::recording; });
        Access::refresh(main);
    }

    void advanceTo(Sample elapsed)
    {
        lifecycleFixture::until([&]
        {
            for (int i = 0; i < blocksPerTick && session.elapsed() < elapsed; ++i) feed();
            tick();
            require(take.state() == State::recording, "Take stopped early");
            return session.elapsed() >= elapsed;
        }, 60000); // T3v-8 feeds one block per 1 ms sleep: 2000 sleeps for 20 s, longer on a loaded PC
        require(session.elapsed() == elapsed, "Recording time is not on requested sample");
    }

    void stopAt(Sample length)
    {
        advanceTo(length - block); // Space reserves the end of the next device buffer
        shortcut(juce::KeyPress::spaceKey);
        require(take.state() == State::stopping, "Space did not request stop");
        feed();
        lifecycleFixture::until([&] { tick(); return take.state() == State::done && !session.busy(); }, 60000);
        require(take.logicalLength() == length && session.showingPlayback(), "Final take length or timeline preparation");
        Access::refresh(main);
        require(view.isShowing() && !view.edits.isLocked(), "Timeline is not editable");
    }

    void record(Sample length) { start(); stopAt(length); }

    // Drive the row/ruler components in their own coordinate systems. mouseDown
    // rounds to a pixel, so use the same integral coordinates for the drag.
    float x(Sample at) { return std::round(Access::x(view, at)); }

    static void gesture(juce::Component& target, float from, float to, float y,
                        int mods = juce::ModifierKeys::leftButtonModifier)
    {
        const auto now = juce::Time::getCurrentTime();
        const auto event = [&](float at)
        {
            return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {at, y},
                juce::ModifierKeys(mods), 1, 0, 0, 0, 0, &target, &target, now, {from, y}, now, 1, at != from);
        };
        target.mouseDown(event(from));
        if (from != to) target.mouseDrag(event(to));
        target.mouseUp(event(to));
    }

    void seek(Sample at)
    {
        auto* ruler = view.findChildWithID("timelineRuler");
        require(ruler && ruler->isShowing(), "Timeline ruler unavailable");
        gesture(*ruler, x(at), x(at), 15);
        feed();
        tick();
        Access::refresh(main);
        require(session.playhead() == at && view.edits.playhead() == at, "Ruler did not seek to requested time");
    }

    void select(Sample at, int mods = 0)
    {
        gesture(Access::rows(view), x(at), x(at), body, mods | juce::ModifierKeys::leftButtonModifier);
    }

    void range(Sample from, Sample to, int offsetPixels = 0)
    {
        gesture(Access::rows(view), x(from), x(to) + offsetPixels, body);
        const auto r = view.edits.selectedRange();
        require(r && r->start == std::min(from, to) && r->start + r->length == std::max(from, to)
                && doc.getSelection().empty(), "Drag must select just the specified time range");
        const auto shown = ko("선택 구간 [") + juce::String(r->start) + ", " + juce::String(r->start + r->length) + ")";
        const auto& label = child<juce::Label>(view, [&](auto& c) { return c.getText().startsWith(shown); });
        require(label.isShowing(), "Range not displayed");
        std::cout << "  " << shown << " samples\n";
    }

    void editKey(int key)
    {
        const auto before = doc.getProject().editRevision;
        Access::key(view, key);
        require(doc.getProject().editRevision > before, "Timeline key did not commit an edit");
        lifecycleFixture::until([&] { tick(); return !session.busy(); });
        Access::refresh(main);
    }

    void menuDelete(Sample at)
    {
        gesture(Access::rows(view), x(at), x(at), body, juce::ModifierKeys::rightButtonModifier);
        auto* menu = juce::Component::getCurrentlyModalComponent();
        require(menu != nullptr, "Context menu not shown");
        const auto before = doc.getProject().editRevision;
        std::cout << "  context menu: range=" << (view.edits.selectedRange() ? "yes" : "no")
                  << " selected clips=" << doc.getSelection().size() << '\n';
        auto& item = child<juce::Component>(*menu, [](juce::Component& c)
        {
            const auto* handler = c.getAccessibilityHandler();
            return handler && handler->getTitle() == ko("삭제 (Delete)");
        });
        require(item.getAccessibilityHandler()->getActions().invoke(juce::AccessibilityActionType::press),
                "Context menu Delete unavailable");
        lifecycleFixture::until([&] { pump(); return doc.getProject().editRevision > before; });
    }

    using Spans = std::vector<std::pair<Sample, Sample>>;
    void expect(const Spans& expected, const char* reason)
    {
        const auto& p = doc.getProject();
        check(p.validate());
        require(p.tracks.size() == 2 && p.tracks[0].kind == TrackKind::cam1 && p.tracks[1].kind == TrackKind::mic,
                "Expected cam1 and mic01 tracks");
        bool match = true;
        for (const auto& track : p.tracks)
        {
            Spans actual;
            for (const auto& c : track.clips.items())
                if (p.isActive(c)) actual.emplace_back(c.timelineStartSample, c.timelineEnd());
            std::sort(actual.begin(), actual.end());
            std::cout << (track.kind == TrackKind::cam1 ? "  cam1" : "  mic01") << " (" << actual.size() << " clips)";
            for (const auto& span : actual) std::cout << " [" << span.first << ", " << span.second << ")";
            std::cout << '\n';
            match &= actual == expected;
        }
        require(match, reason);
    }
};

void contextDelete()
{
    App app;
    app.record(sec(10));
    app.range(sec(3), sec(5));
    app.menuDelete(sec(4));
    app.expect({{0, sec(3)}, {sec(5), sec(10)}}, "Context Delete must preserve both sides of the range");
}

void trimAfterDelete()
{
    App app;
    app.record(sec(10));
    click(app.controls.recordTab);
    app.record(sec(6));
    app.range(sec(3), sec(5));
    app.editKey(juce::KeyPress::deleteKey);
    app.expect({{0, sec(3)}, {sec(5), sec(10)}, {sec(10), sec(16)}}, "First cut must leave all other time in place");
    std::cout << "  selected after Delete: " << app.doc.getSelection().size() << '\n';
    // Centre of the rear handle, just inside the first take.
    App::gesture(Access::rows(app.view), app.x(sec(10)) - 5, app.x(sec(9)) - 5, body);
    app.expect({{0, sec(3)}, {sec(5), sec(9)}, {sec(10), sec(16)}}, "Only the grabbed fragment and its mic may shorten");
}

void overwriteDelete()
{
    App app;
    app.record(sec(20));
    app.seek(sec(5));
    app.record(sec(3));
    app.expect({{0, sec(5)}, {sec(5), sec(8)}, {sec(8), sec(20)}}, "Overwrite did not leave both original pieces");
    app.select(sec(2));
    std::cout << "  selected from front piece: " << app.doc.getSelection().size() << '\n';
    app.editKey(juce::KeyPress::deleteKey);
    app.expect({{sec(5), sec(8)}, {sec(8), sec(20)}}, "Deleting the front piece must preserve the original tail");
}

float splitAtFive(App& app)
{
    app.record(sec(10));
    app.select(sec(2));
    app.seek(sec(5));
    app.editKey('S');
    app.expect({{0, sec(5)}, {sec(5), sec(10)}}, "S must split the linked take");
    require(app.doc.getSelection().size() == 4, "Both split handles must be selected");
    return app.x(sec(5)) + 5; // right clip's painted handle spans x+3 to x+7
}

void splitHandle()
{
    // Start both gestures from a fresh split. A click would collapse the
    // selection and change the hit test for a subsequent drag.
    TimelineAction action;
    {
        App app;
        const juce::Point<float> down{splitAtFive(app), body};
        const auto to = down.translated(app.x(sec(6)) - app.x(sec(5)), 0);
        Access::mouse(app.view, 0, down, down);
        Access::mouse(app.view, 1, to, down);
        require(app.view.edits.dragPreview() != nullptr, "Handle drag did not start");
        action = app.view.edits.dragAction();
        std::cout << "  drag on right handle: " << TimelineEditController::text(action) << '\n';
        Access::mouse(app.view, 2, to, down);
    }
    App app;
    const auto handle = splitAtFive(app);
    App::gesture(Access::rows(app.view), handle, handle, body);
    app.editKey(juce::KeyPress::deleteKey);
    app.expect({{0, sec(5)}}, "Clicking the right clip's left handle must keep the left clip");
    require(action == TimelineAction::trimIn, "Right clip's left handle must trim the start");
}

void linkedMove()
{
    App app;
    app.record(sec(4));
    click(app.controls.recordTab);
    app.record(sec(4));
    app.select(sec(2));
    app.select(sec(6), juce::ModifierKeys::ctrlModifier);
    require(app.doc.getSelection().size() == 4 && app.view.edits.explicitSelection().size() == 2,
            "Both linked takes must appear selected from two camera clicks");
    App::gesture(Access::rows(app.view), app.x(sec(6)), app.x(sec(16)), TimelineLayout::rowHeight + 15);
    std::cout << "  selected clips before and after mic drag: 4 -> " << app.doc.getSelection().size() << '\n';
    app.expect({{sec(10), sec(14)}, {sec(14), sec(18)}}, "Dragging the selected mic must move both takes by ten seconds");
}

void snappedDelete()
{
    App app;
    constexpr Sample seam = sec(5) + 480;
    app.record(seam);
    click(app.controls.recordTab);
    app.record(sec(5));
    app.expect({{0, seam}, {seam, seam + sec(5)}}, "Takes must meet at 5.010 seconds");
    app.range(sec(7), seam, 3); // approach from the right, let the magnet resolve the subpixel seam
    app.editKey(juce::KeyPress::deleteKey);
    app.expect({{0, seam}, {sec(7), seam + sec(5)}}, "Delete must start at the selected sample, not an earlier video frame");
}

struct Materials
{
    juce::File folder;
    double first, last;
};

Materials materials(App& app, bool selected)
{
    auto& dialog = exportDialog(app.main);
    auto& controller = exportController(dialog);
    // The export dialog's own timer releases its recording reservation.
    lifecycleFixture::until([&] { pump(); return controller.activityState() == ExportActivity::State::idle; });
    click(app.controls.exportButton);
    if (selected)
    {
        auto& choice = child<juce::ComboBox>(dialog, [](auto& c) { return c.getItemText(1) == ko("선택 구간"); });
        require(choice.isEnabled(), "Range selector disabled");
        choice.setSelectedItemIndex(1, juce::sendNotificationSync);
    }
    const auto seconds = [&](const juce::String& label)
    {
        auto& editor = child<juce::TextEditor>(dialog, [&](auto& e) { return e.getTooltip() == label; });
        return editor.getText().getDoubleValue();
    };
    const auto first = seconds(ko("선택 구간 시작 (초)")), last = seconds(ko("선택 구간 끝 (초)"));
    std::cout << "  export fields [" << first << ", " << last << ") seconds\n";
    click(child<juce::TextButton>(dialog, [](auto& b) { return b.getButtonText() == ko("내보내기"); }));
    controller.wait();
    const auto result = controller.status();
    require(result.state == ExportController::State::completed, ("Material export failed: " + result.error).toRawUTF8());
    return {result.outputDirectory, first, last};
}

void selectedExport()
{
    App app;
    // Give the AAC worker time to consume the 20 s tone before the accelerated
    // driver fills its four-second queue. Keep the original block and take sizes.
    app.blocksPerTick = 1;
    app.record(sec(20));
    app.range(sec(3), sec(5));
    const auto [folder, first, last] = materials(app, true);
    const auto manifest = juce::JSON::parse(folder.getChildFile("export-manifest.json"));
    const auto start = Sample(manifest["range"]["requestedStartSample"]);
    const auto end = Sample(manifest["range"]["requestedEndSample"]);
    const auto wav = WavExportWriter::inspect(folder.getChildFile("mic01.wav"));
    const auto camera = MediaIndex().openVideo(folder.getChildFile("cam1.mp4"), rate);
    std::cout << "  export requested [" << start << ", " << end << "), cam1.mp4 " << camera->packets.size()
              << " frames, mic01.wav " << wav.sampleCount << " samples\n";
    require(first == 3 && last == 5 && start == sec(3) && end == sec(5)
            && Sample(wav.sampleCount) == sec(2) && camera->packets.size() == 60,
            "Unmodified selected-range fields must export only 3-5 seconds");
}

void reopenSelectedExport()
{
    App app;
    app.record(sec(4));
    click(app.controls.recordTab);
    app.record(sec(6));
    const auto revision = app.doc.getProject().editRevision;
    const auto exportAndClose = [&](int from, int to)
    {
        const auto [folder, first, last] = materials(app, true);
        const auto range = juce::JSON::parse(folder.getChildFile("export-manifest.json"))["range"];
        require(first == from && last == to && Sample(range["requestedStartSample"]) == sec(from)
                && Sample(range["requestedEndSample"]) == sec(to) && app.doc.getProject().editRevision == revision,
                "Reopening must use the latest selection without an intervening edit");
        auto& dialog = exportDialog(app.main);
        auto* window = dialog.findParentComponentOfClass<juce::DocumentWindow>();
        require(window, "Missing export window");
        window->closeButtonPressed();
        lifecycleFixture::until([&] { pump(); return !app.session.busy() && !dialog.isShowing(); });
    };
    app.select(sec(2));
    exportAndClose(0, 4);
    app.select(sec(7));
    exportAndClose(4, 10);

    auto* ruler = app.view.findChildWithID("timelineRuler");
    require(ruler && ruler->isShowing(), "Timeline ruler unavailable");
    App::gesture(*ruler, app.x(sec(3)), app.x(sec(6)), 15,
                 juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier);
    require(!app.doc.getSelection().empty(), "Ruler range must take precedence over the selected clip");
    exportAndClose(3, 6);

    auto& toolbar = editToolbar(app.view);
    child<juce::TextEditor>(toolbar, [](auto& e) { return e.getTooltip() == ko("선택 구간 시작 · 정수 샘플"); }).setText(juce::String(sec(1)));
    child<juce::TextEditor>(toolbar, [](auto& e) { return e.getTooltip() == ko("선택 구간 끝 · 정수 샘플"); }).setText(juce::String(sec(8)));
    click(child<juce::TextButton>(toolbar, [](auto& b) { return b.getButtonText() == ko("구간 선택"); }));
    exportAndClose(1, 8);
}

void playbackAndWav()
{
    App app;
    app.record(sec(4));
    app.range(sec(1), sec(2));
    app.editKey(juce::KeyPress::deleteKey);
    app.expect({{0, sec(1)}, {sec(2), sec(4)}}, "Delete must create a one-second silent gap");
    app.seek(0);
    click(app.view.transport.play);
    // Read the mapped device output. Locate each block by the transport's
    // submitted samples, excluding pre-roll silence and the start/stop ramps.
    std::vector<float> heard;
    lifecycleFixture::until([&]
    {
        app.feed();
        const auto state = transportState(app.session);
        require(!state.underruns, "Underrun during playback");
        if (state.state == TransportState::playing)
        {
            require(state.submittedEnd == Sample(heard.size()) + block, "Playback sample alignment");
            heard.insert(heard.end(), app.left.begin(), app.left.end());
        }
        app.tick();
        return Sample(heard.size()) >= sec(3);
    });
    click(app.view.transport.stop);
    const auto file = materials(app, false).folder.getChildFile("mic01.wav");
    juce::WavAudioFormat format;
    std::unique_ptr<juce::AudioFormatReader> reader(format.createReaderFor(file.createInputStream().release(), true));
    require(reader && reader->sampleRate == rate && reader->numChannels == 1 && reader->bitsPerSample == 24
            && reader->lengthInSamples == sec(4), "Expected full mono PCM24 material");
    std::vector<float> wav(heard.size());
    float* output = wav.data();
    require(reader->read(&output, 1, 0, int(wav.size())), "Read mic01.wav");
    // Compare half a second on either side, including the entire silent gap.
    // Matching unaffected PCM on both sides rules out offset or level errors.
    constexpr int fade = rate * 3 / 1000;
    constexpr float tolerance = 1.0f / 8388608;
    int before = 0, after = 0;
    for (int i = rate / 2; i < 5 * rate / 2; ++i)
    {
        if (i >= rate && i < 2 * rate)
            require(heard[i] == 0 && wav[i] == 0, "Silent gap changed");
        if (std::abs(heard[i] - wav[i]) <= tolerance) continue;
        if (i >= rate - fade && i < rate) ++before;
        else if (i >= 2 * rate && i < 2 * rate + fade) ++after;
        else throw std::runtime_error("PCM differs away from the cut");
    }
    require(std::abs(heard[rate / 2]) > 0.1f && std::abs(heard[2 * rate + block]) > 0.1f, "Missing recorded tone");
    for (const int i : {rate - fade / 2, rate - 1, 2 * rate, 2 * rate + fade / 2})
        std::cout << "  sample " << i << ": playback=" << heard[i] << " WAV=" << wav[i] << '\n';
    std::cout << "  differing samples within 3 ms: before=" << before << " after=" << after << '\n';
    require(before == 0 && after == 0, "Playback and mic01.wav must agree on both cut envelopes");
}

void liveMarkers()
{
    App app;
    require(app.doc.getProject().markers.empty(), "Start with no markers");
    app.start();
    for (const auto at : {sec(1), sec(3)})
    {
        app.advanceTo(at);
        pump();
        app.shortcut('M');
        auto* prompt = dynamic_cast<juce::AlertWindow*>(juce::Component::getCurrentlyModalComponent());
        require(prompt && prompt->getTextEditor("markerName"), "M did not open the name prompt");
        auto* editor = prompt->getTextEditor("markerName");
        editor->grabKeyboardFocus();
        require(editor->getPeer()->handleKeyPress(juce::KeyPress::returnKey, 0), "Enter did not confirm marker");
        lifecycleFixture::until([&] { pump(); return juce::Component::getCurrentlyModalComponent() == nullptr; });
    }
    app.stopAt(sec(4));
    const auto& marks = app.doc.getProject().markers;
    require(marks.size() == 2 && marks[0].sample == sec(1) && marks[1].sample == sec(3), "Marker count or position changed");
    auto& tabs = child<juce::TabbedComponent>(app.view, [](auto&) { return true; });
    tabs.setCurrentTabIndex(1);
    auto* panel = dynamic_cast<MarkerPanel*>(tabs.getCurrentContentComponent());
    require(panel && panel->isShowing(), "Marker list did not open");
    const auto file = app.root.getChildFile("markers.txt");
    chooseMarkerFile(*panel, file); // only replace the native save picker
    click(child<juce::TextButton>(*panel, [](auto& b) { return b.getButtonText() == ko("텍스트로 내보내기"); }));
    require(file.existsAsFile(), "Marker export missing");
    auto lines = juce::StringArray::fromLines(file.loadFileAsString());
    lines.removeEmptyStrings();
    std::cout << lines.joinIntoString(" / ") << '\n';
    require(lines.size() == 2 && lines[0] == ko("00:01 마커 1") && lines[1] == ko("00:03 마커 2"),
            "Default live marker numbers must advance in the text export");
}
}

// Share the synthetic live slot with T4v without compiling the capture/session sources twice.
namespace recorder_test
{
void connectAuditDevices(gocue::recorder::RecorderSession& session, gocue::recorder::UserSettings& settings)
{
    connectDevices(session, settings);
}
void releaseAuditPreview(gocue::recorder::RecorderSession& session, unsigned slot)
{
    releasePreview(session, slot);
}
}

int runAudit1213T3vTests()
{
    juce::ScopedJuceInitialiser_GUI gui;
    recorder_test::Suite suite;
    suite.test("audit1213 T3v-1: context Delete inside range", contextDelete);
    suite.test("audit1213 T3v-2: trim after range Delete", trimAfterDelete);
    suite.test("audit1213 T3v-3: delete front after overwrite", overwriteDelete);
    suite.test("audit1213 T3v-4: right clip handle after S", splitHandle);
    suite.test("audit1213 T3v-5: move Ctrl selection by linked mic", linkedMove);
    suite.test("audit1213 T3v-6: Delete at snapped 5.010 s seam", snappedDelete);
    suite.test("audit1213 T3v-8: export selected 3-5 seconds", selectedExport);
    suite.test("Reopen export for another clip, a ruler selection and an entered sample range", reopenSelectedExport);
    suite.test("audit1213 T3v-9: playback and mic WAV at cut", playbackAndWav);
    suite.test("audit1213 T3v-11: default live marker numbers", liveMarkers);
    std::cout << "audit1213-t3v: " << suite.passed << " passed, " << suite.failed << " failed\n";
    return suite.failed ? 1 : 0;
}
