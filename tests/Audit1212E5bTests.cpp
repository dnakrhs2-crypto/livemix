#include "VolumeCueUiTestSupport.h"
#include "ui/GainControl.h"
#include "ui/PluginChainComponent.h"
#include "ui/WaveformView.h"

#include <cmath>
#include <optional>

namespace gocue::tests
{
namespace
{
using namespace volume_ui;
using Component = juce::Component;
using Key = juce::KeyPress;
using Mods = juce::ModifierKeys;
using Point = juce::Point<float>;
using Editor = juce::TextEditor;
using Combo = juce::ComboBox;

// Let the peer hit-test even disabled components. Deliver queued focus notifications
// after each event, including between the mouse press and release.
void pointer (Component& target, Point at, int clicks = 1, std::optional<Point> dragTo = {})
{
    exposeForPointer (target, at);
    auto* top = target.getTopLevelComponent();
    static juce::int64 time = 0;
    time = juce::jmax (time + 1000, juce::Time::currentTimeMillis());
    auto send = [&] (Point p, juce::ModifierKeys mods)
    {
        top->getPeer()->handleMouseEvent (juce::MouseInputSource::InputSourceType::mouse,
                                         top->getLocalPoint (&target, p), mods, 0, 0, time++, {}, 0);
        dispatch();
    };
    send (at, {});
    for (int i = 0; i < clicks; ++i)
    {
        send (at, Mods::leftButtonModifier);
        if (dragTo)
        {
            send ((at + *dragTo) * 0.5f, Mods::leftButtonModifier);
            send (*dragTo, Mods::leftButtonModifier);
        }
        send (dragTo.value_or (at), {});
    }
}

bool click (juce::Button* button)
{
    if (button == nullptr || ! button->isEnabled()) return false;
    button->triggerClick();
    dispatch();
    return true;
}

bool type (Editor* editor, const juce::String& value, bool enter = true)
{
    if (editor == nullptr || ! editor->isEnabled()) return false;
    editor->grabKeyboardFocus();
    editor->selectAll();
    editor->insertTextAtCaret (value);
    dispatch();
    if (! editor->hasKeyboardFocus (false) || editor->getText() != value) return false;
    if (! enter) return true;
    const bool handled = editor->getPeer()->handleKeyPress (Key (Key::returnKey));
    dispatch();
    return handled;
}

// As in BasicPlaybackFieldsTests, match the field immediately to the right of its label.
template <typename Field>
Field* beside (Component& label)
{
    Field* nearest = nullptr;
    for (auto* c : label.getParentComponent()->getChildren())
        if (auto* field = dynamic_cast<Field*> (c); field != nullptr && field->getY() == label.getY()
            && field->getX() >= label.getRight() && (nearest == nullptr || field->getX() < nearest->getX()))
            nearest = field;
    return nearest;
}

template <typename Field>
Field* labelled (Component& page, const juce::String& name)
{
    auto* label = child<juce::Label> (page, [&] (auto& l) { return l.getText() == name; });
    return label != nullptr ? beside<Field> (*label) : nullptr;
}

struct InspectorFixture : Fixture
{
    InspectorFixture()
    {
        hiddenMain();
        command (CommandIDs::newProject);
        document().settings.autoBackup = false;
        settle();
        dispatch();
    }

    Component* tab (const juce::String& name)
    {
        auto* tabs = child<juce::TabbedComponent> (inspector());
        const int index = tabs != nullptr ? tabs->getTabNames().indexOf (name) : -1;
        if (index < 0) return nullptr;
        tabs->setCurrentTabIndex (index);
        dispatch();
        return tabs->getCurrentContentComponent();
    }

    bool row (int index)
    {
        auto* list = child<juce::TableListBox> (table());
        if (list == nullptr) return false;
        pointer (*list, list->getCellPosition (CueTable::colName, index, true).getCentre().toFloat());
        return document().cues.getSelectedIndex() == index;
    }

    bool shortcut (int code, int mods = Mods::commandModifier)
    {
        const Key k (code, mods, 0);
        auto* focus = Component::getCurrentlyFocusedComponent();
        const bool handled = focus != nullptr && key (k, *focus);
        release (k);
        dispatch();
        return handled;
    }

    bool drop (juce::Point<int> position, const juce::StringArray& files)
    {
        juce::ComponentPeer::DragInfo info;
        info.position = position;
        info.files = files;
        auto* peer = main->getPeer();
        peer->handleDragMove (info);
        const bool accepted = peer->handleDragDrop (info);
        dispatch();
        return accepted;
    }

    bool addMusicPair()
    {
        const auto first = addSound ("First");
        const auto second = scratch.folder.getChildFile ("Second.wav");
        return first.file.copyFileTo (second)
            && drop (main->getLocalPoint (&table(), table().getLocalBounds().getCentre()), { second.getFullPathName() })
            && document().cues.size() == 2 && document().cues.get (1).file == second;
    }

    // Different amplitudes identify the beginning, 30s and 75s in the rendered block.
    bool importLongSound()
    {
        const auto file = scratch.folder.getChildFile ("Long.wav");
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> stream (file.createOutputStream());
        auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (44100)
                                                 .withNumChannels (1).withBitsPerSample (16));
        if (writer == nullptr) return false;
        juce::AudioBuffer<float> second (1, 44100);
        for (int i = 0; i < 120; ++i)
        {
            juce::FloatVectorOperations::fill (second.getWritePointer (0), i < 20 ? 0.125f : i < 70 ? 0.25f : 0.5f, 44100);
            if (! writer->writeFromAudioSampleBuffer (second, 0, 44100)) return false;
        }
        writer.reset();
        return drop (main->getLocalPoint (&table(), table().getLocalBounds().getCentre()), { file.getFullPathName() })
            && document().cues.size() == 1 && document().cues.get (0).durationSeconds == 120.0;
    }

    float renderPeak()
    {
        juce::AudioBuffer<float> block (2, 512);
        engine.renderBlock (block, 512);
        return block.getMagnitude (0, 512);
    }

    std::optional<AudioEngine::PlayingCue> position (const juce::Uuid& id)
    {
        for (const auto& p : engine.getPlayingCues())
            if (p.id == id) return p;
        return {};
    }

    WaveformView* waveform()
    {
        auto* page = tab (ko ("재생"));
        return page != nullptr ? child<WaveformView> (*page) : nullptr;
    }
};

class Audit1212E5bTests final : public juce::UnitTest
{
public:
    Audit1212E5bTests() : UnitTest ("Audit1212 E5b", "Enqueue") {}

    void runTest() override
    {
        pasteControl();
        pasteLevels();
        editLoadedCue();
        dropNearNotes();
        seekExtendedRegion();
        deleteEnvelopePoint();
        editTrigger();
        retargetFade();
        undoMarkerDrag();
        lockedPlugin();
        replaceInFileField();
        keyboardPointSelection();
        switchWhileTyping();
        switchPatchFields();
        undoCurveDrag();
        incompleteProperties();
        changeStopFade();
    }

private:
    bool require (bool ok, const juce::String& description)
    {
        expect (ok, description);
        return ok;
    }

    bool paste (InspectorFixture& f, bool levelsOnly)
    {
        if (! f.shortcut ('V', Mods::commandModifier | Mods::shiftModifier)) return false;
        auto* dialog = dynamic_cast<juce::DialogWindow*> (Component::getCurrentlyModalComponent());
        auto* page = dialog != nullptr ? dialog->getContentComponent() : nullptr;
        if (page == nullptr) return false;

        juce::StringArray selected;
        for (auto* c : page->getChildren())
            if (auto* toggle = dynamic_cast<juce::ToggleButton*> (c))
            {
                const auto property = toggle->getButtonText().upToFirstOccurrenceOf (" (", false, false);
                if (levelsOnly && toggle->getToggleState() != (property == ko ("레벨")))
                    click (toggle);
                if (toggle->getToggleState()) selected.add (property);
            }
        logMessage ("checked = " + selected.joinIntoString (", "));
        if (levelsOnly && (selected.size() != 1 || ! selected.contains (ko ("레벨")))) return false;
        return click (child<juce::TextButton> (*page, [] (auto& b) { return b.getButtonText() == ko ("붙여넣기"); }));
    }

    static Component* setAction (InspectorFixture& f, ControlKind kind)
    {
        auto* page = f.tab (ko ("동작"));
        auto* combo = page != nullptr ? labelled<Combo> (*page, ko ("동작")) : nullptr;
        if (combo == nullptr) return nullptr;
        combo->setSelectedId ((int) kind + 1, juce::sendNotificationSync);
        dispatch();
        return page;
    }

    void pasteControl()
    {
        beginTest (ko ("audit1212 E5b-06: 기본 속성 붙여넣기는 정지 동작을 유지한다"));
        InspectorFixture f;
        if (! require (f.addMusicPair(), "two audio files")) return;
        auto& cues = f.document().cues;
        const auto a = cues.get (0).id;
        const auto b = cues.get (1).id;
        if (! require (f.row (0) && f.command (CommandIDs::addControlCue) && f.row (2)
                       && f.command (CommandIDs::addControlCue) && setAction (f, ControlKind::stop) != nullptr
                       && cues.size() == 4 && cues.get (1).control.kind == ControlKind::start
                       && cues.get (1).control.targetId == a && cues.get (3).control.kind == ControlKind::stop
                       && cues.get (3).control.targetId == b, "Start A and Stop B")) return;
        if (! require (f.row (1) && f.shortcut ('C') && f.row (3) && paste (f, false), "paste with defaults")) return;

        const auto& control = cues.get (3).control;
        logMessage (juce::String ("Stop B -> ") + (control.kind == ControlKind::start ? "Start"
                                                   : control.kind == ControlKind::stop ? "Stop" : "other")
                    + (control.targetId == b ? " B" : " (target changed)"));
        expect (control.kind == ControlKind::stop && control.targetId == b, "keep Stop B");
    }

    void pasteLevels()
    {
        beginTest (ko ("audit1212 E5b-07: 재생 중 0% 레벨만 붙여넣으면 즉시 무음이 된다"));
        InspectorFixture f;
        f.addSound ("Silent");
        const auto live = f.addSound ("Live");
        auto& cues = f.document().cues;
        auto* basic = f.tab (ko ("기본"));
        auto* slider = basic != nullptr ? child<GainSlider> (*basic) : nullptr;
        if (! require (slider != nullptr && click (child<GainUnitButton> (*basic)), "percent gain control")) return;
        slider->setValue (Cue::minGainDb, juce::sendNotificationSync);
        if (! require (cues.get (0).gainDb == Cue::minGainDb && f.row (0) && f.shortcut ('C')
                       && f.row (1) && f.command (CommandIDs::go), "copy 0%, GO on Live")) return;
        f.settle();
        const auto before = f.renderPeak();
        if (! require (before > 0.05f && f.row (1) && paste (f, true), "levels only on audible cue")) return;
        f.settle();
        const auto after = f.renderPeak();
        const auto playing = f.position (live.id);
        if (! require (playing && ! playing->loaded && cues.get (1).gainDb == Cue::minGainDb,
                       "0% in document, target still running")) return;
        auto shown = [&] (const char* tab)
        {
            auto* page = f.tab (ko (tab));
            auto* gain = page != nullptr ? child<GainSlider> (*page) : nullptr;
            auto* label = gain != nullptr ? child<juce::Label> (*gain) : nullptr;
            return label != nullptr ? label->getText() : juce::String();
        };
        const auto basicValue = shown ("기본");
        const auto playbackValue = shown ("재생");
        f.command (CommandIDs::undo);
        f.settle();
        const auto undone = f.renderPeak();
        f.command (CommandIDs::redo);
        f.settle();
        const auto redone = f.renderPeak();
        logMessage ("basic/playback = " + basicValue + "/" + playbackValue + ", live dB = "
                    + juce::String (playing->liveGainDb, 1) + ", peak before/paste/undo/redo = "
                    + juce::String (before, 5) + "/" + juce::String (after, 5) + "/" + juce::String (undone, 5)
                    + "/" + juce::String (redone, 5));
        expect (basicValue == "0.0 %" && playbackValue == "0.0 %" && after < 1.0e-5f
                && undone > 0.05f && redone < 1.0e-5f, "silence on paste and redo, audible on undo");
    }

    void editLoadedCue()
    {
        beginTest (ko ("audit1212 E5b-08: 이름을 바꿔도 GO는 로드한 30초에서 시작한다"));
        InspectorFixture f;
        if (! require (f.importLongSound() && f.row (0) && f.shortcut ('T'), "Ctrl+T on 120 s file")) return;
        const auto id = f.document().cues.get (0).id;
        auto* alert = dynamic_cast<juce::AlertWindow*> (Component::getCurrentlyModalComponent());
        if (! require (alert != nullptr && type (alert->getTextEditor ("time"), "30", false)
                       && click (alert->getButton (0)), "load at 30 s")) return;
        f.settle();
        const auto loaded = f.position (id);
        if (! require (loaded && loaded->loaded && std::abs (loaded->filePositionSeconds - 30.0) < 0.01,
                       "engine loaded at 30 s")) return;
        auto* basic = f.tab (ko ("기본"));
        if (! require (basic != nullptr && type (labelled<Editor> (*basic, ko ("이름")), "Renamed")
                       && f.document().cues.get (0).name == "Renamed", "commit name")) return;
        f.settle();
        const auto renamed = f.position (id);
        f.command (CommandIDs::go);
        const auto peak = f.renderPeak();
        const auto playing = f.position (id);
        if (! require (playing && ! playing->loaded, "GO started the cue")) return;
        logMessage ("loaded/renamed/GO (s) = " + juce::String (loaded->filePositionSeconds, 4) + "/"
                    + (renamed ? juce::String (renamed->filePositionSeconds, 4) : "unloaded")
                    + "/" + juce::String (playing->filePositionSeconds, 4) + ", peak = " + juce::String (peak, 5));
        expect (std::abs (playing->filePositionSeconds - 30.0) < 0.05 && std::abs (peak - 0.25f) < 0.001f,
                "play the 30 s section");
    }

    void dropNearNotes()
    {
        beginTest (ko ("audit1212 E5b-11: 메모 옆 빈 곳에 놓은 두 파일은 새 큐로 추가된다"));
        InspectorFixture f;
        const auto original = f.addSound ("Original");
        const auto a = f.scratch.folder.getChildFile ("A.wav");
        const auto b = f.scratch.folder.getChildFile ("B.wav");
        auto* page = f.tab (ko ("기본"));
        auto* notes = page != nullptr ? child<juce::Label> (*page, [] (auto& l) { return l.getText() == ko ("메모"); }) : nullptr;
        if (! require (notes != nullptr && original.file.copyFileTo (a) && original.file.copyFileTo (b),
                       "two audio files and notes label")) return;
        auto* panel = notes->getParentComponent();
        const auto p = f.main->getLocalPoint (panel, juce::Point<int> (notes->getX() - 6, notes->getBounds().getCentreY()));
        if (! require (f.main->getComponentAt (p) == panel && f.drop (p, { a.getFullPathName(), b.getFullPathName() }),
                       "drop on blank background beside notes")) return;

        auto& cues = f.document().cues;
        juce::StringArray files;
        bool unchanged = false;
        for (int i = 0; i < cues.size(); ++i)
        {
            const auto& cue = cues.get (i);
            files.add (cue.file.getFileName());
            if (cue.id == original.id) unchanged = cue.file == original.file;
        }
        logMessage ("cues = " + juce::String (cues.size()) + ", files = " + files.joinIntoString (", "));
        expect (unchanged && cues.size() == 3 && files.contains ("A.wav") && files.contains ("B.wav"),
                "keep tone.wav and add A.wav and B.wav");
    }

    void seekExtendedRegion()
    {
        beginTest (ko ("audit1212 E5b-12: 끝을 90초로 늘린 뒤 파형에서 75초로 이동한다"));
        InspectorFixture f;
        if (! require (f.importLongSound(), "120 s file")) return;
        auto& cues = f.document().cues;
        const auto id = cues.get (0).id;
        auto* page = f.tab (ko ("재생"));
        auto* wave = page != nullptr ? child<WaveformView> (*page) : nullptr;
        auto* end = page != nullptr ? labelled<Editor> (*page, ko ("끝")) : nullptr;
        if (! require (wave != nullptr && type (end, "1:00") && cues.get (0).regionEnd() == 60.0
                       && f.command (CommandIDs::go), "play first minute")) return;
        f.settle();
        const auto initial = f.position (id);
        if (! require (initial && ! initial->loaded && initial->lengthSeconds == 60.0 && type (end, "1:30"),
                       "extend while playing")) return;
        f.settle();
        const auto extended = f.position (id);
        if (! require (extended && extended->lengthSeconds == 90.0 && cues.get (0).regionEnd() == 90.0,
                       "document and player now end at 90 s")) return;

        pointer (*wave, { wave->getWidth() * (75.0f / 120.0f), wave->getHeight() * 0.5f });
        const double cursor = wave->getCursorSeconds();
        const auto peak = f.renderPeak();
        const auto playing = f.position (id);
        if (! require (std::abs (cursor - 75.0) < 0.1 && playing && ! playing->loaded, "waveform click at 75 s")) return;
        logMessage ("end 60 -> 90, cursor/player (s) = " + juce::String (cursor, 4) + "/"
                    + juce::String (playing->filePositionSeconds, 4) + ", peak = " + juce::String (peak, 5));
        expect (std::abs (playing->filePositionSeconds - cursor) < 0.05
                && std::abs (peak - 0.5f) < 0.001f, "play the clicked 75 s section");
    }

    void deleteEnvelopePoint()
    {
        beginTest (ko ("audit1212 E5b-14: 마커 다음에 선택한 엔벨로프 점만 Delete로 지운다"));
        InspectorFixture f;
        f.addSound();
        auto& cues = f.document().cues;
        cues.update (0, [] (Cue& c)
        {
            c.audio.slices = { { 0.25, 2 } };
            c.audio.envelope.enabled = c.audio.envelope.lockToTrim = true;
            c.audio.envelope.points = { { 0, 1 }, { 0.75, 0.5 }, { 1, 1 } };
        });
        auto* wave = f.waveform();
        if (! require (wave != nullptr, "waveform")) return;
        pointer (*wave, { wave->getWidth() * 0.25f, 22.0f });
        pointer (*wave, { wave->getWidth() * 0.75f, wave->getHeight() * 0.5f });
        if (! require (wave->hasKeyboardFocus (false) && wave->getCursorSeconds() == 0.0
                       && cues.get (0).audio.envelope.points.size() == 3 && f.shortcut (Key::deleteKey, 0),
                       "Delete on existing point, no new point or seek")) return;
        const auto& audio = cues.get (0).audio;
        const auto& points = audio.envelope.points;
        logMessage ("markers/points 1/3 -> " + juce::String ((int) audio.slices.size()) + "/" + juce::String ((int) points.size()));
        expect (audio.slices.size() == 1 && audio.slices.front().seconds == 0.25 && audio.slices.front().playCount == 2
                && points.size() == 2 && points.front().x == 0 && points.back().x == 1, "keep marker and both endpoints");
    }

    void editTrigger()
    {
        beginTest (ko ("audit1212 E5b-15: Enter 없이 다른 행으로 이동해도 A의 트리거 시각을 저장한다"));
        InspectorFixture f;
        f.addSound ("A");
        f.addSound ("B");
        auto& cues = f.document().cues;
        auto* page = f.tab (ko ("트리거"));
        auto* toggle = page != nullptr ? child<juce::ToggleButton> (*page, [] (auto& t)
            { return t.getButtonText().startsWith (ko ("시간 트리거")); }) : nullptr;
        if (! require (click (toggle) && cues.get (0).wallClock.enabled, "enable A wall clock")) return;
        auto* hour = beside<Editor> (*toggle);
        if (! require (type (hour, "09") && cues.get (0).wallClock.hour == 9 && type (hour, "17", false),
                       "A at 09, type 17 without Enter")) return;
        if (! require (f.row (1) && f.row (0), "click B, return to A")) return;
        const auto& a = cues.get (0).wallClock;
        const auto& b = cues.get (1).wallClock;
        logMessage ("typed 17, A/B hours = " + juce::String (a.hour) + "/" + juce::String (b.hour)
                    + ", A editor = " + hour->getText());
        expect (a.enabled && a.hour == 17 && hour->getText().getIntValue() == 17 && ! b.enabled && b.hour == 0,
                "commit 17 to A only");
    }

    void retargetFade()
    {
        beginTest (ko ("audit1212 E5b-17: 대상 변경에서 페이드의 새 대상으로 다른 음원을 고른다"));
        InspectorFixture f;
        if (! require (f.addMusicPair(), "two audio files")) return;
        auto& cues = f.document().cues;
        const auto first = cues.get (0).id;
        const auto second = cues.get (1);
        if (! require (f.row (0) && f.command (CommandIDs::addFadeCue) && cues.get (1).fade.targetId == first
                       && f.row (2) && f.command (CommandIDs::addControlCue), "fade on First, control cue")) return;
        const auto fade = cues.get (1);
        auto* page = setAction (f, ControlKind::target);
        if (! require (page != nullptr && cues.get (3).control.kind == ControlKind::target, "target action")) return;
        auto choose = [] (Combo* box, const Cue& cue)
        {
            if (box != nullptr && box->isShowing() && box->isEnabled())
                for (int i = 0; i < box->getNumItems(); ++i)
                    if (box->getItemText (i).endsWith (" " + cue.name))
                    {
                        box->setSelectedItemIndex (i, juce::sendNotificationSync);
                        dispatch();
                        return true;
                    }
            return false;
        };
        if (! require (choose (labelled<Combo> (*page, ko ("대상 큐")), fade)
                       && cues.get (3).control.targetId == fade.id, "choose fade as target cue")) return;
        auto* replacement = labelled<Combo> (*page, ko ("새 대상"));
        if (! require (replacement != nullptr && replacement->isShowing(), "new target dropdown")) return;
        juce::StringArray items;
        for (int i = 0; i < replacement->getNumItems(); ++i) items.add (replacement->getItemText (i));
        logMessage ("new target choices = " + items.joinIntoString (" | "));
        expect (choose (replacement, second) && cues.get (3).control.secondTargetId == second.id, "select Second");
    }

    void undoMarkerDrag()
    {
        beginTest (ko ("audit1212 E5b-25: Ctrl+Z 한 번으로 마커 드래그를 되돌린다"));
        InspectorFixture f;
        f.addSound();
        auto& doc = f.document();
        doc.cues.update (0, [] (Cue& c) { c.audio.slices = { { 0.25, 2 } }; });
        auto* wave = f.waveform();
        if (! require (wave != nullptr, "waveform")) return;
        auto marker = [&]
        {
            const auto& slices = doc.cues.get (0).audio.slices;
            return slices.size() == 1 ? slices.front().seconds : -1.0;
        };
        const double start = marker();
        pointer (*wave, { wave->getWidth() * 0.25f, 22.0f }, 1, Point { wave->getWidth() * 0.65f, 22.0f });
        const double moved = marker();
        if (! require (std::abs (moved - 0.65) < 0.01 && doc.canUndo() && f.shortcut ('Z'), "drag then Ctrl+Z")) return;
        const double once = marker();
        auto trace = "marker (s) = " + juce::String (start, 4) + " -> " + juce::String (moved, 4)
                   + ", undo 1 = " + juce::String (once, 4);
        if (once != start && doc.canUndo() && f.shortcut ('Z'))
            trace += ", undo 2 = " + juce::String (marker(), 4);
        logMessage (trace);
        expectWithinAbsoluteError (once, start, 0.001, "restore after one Ctrl+Z");
    }

    void replaceInFileField()
    {
        beginTest ("E5b-11 file field replaces only the selected audio cue, show mode locks it");
        InspectorFixture f;
        const auto original = f.addSound();
        const auto replacement = f.scratch.folder.getChildFile ("Replacement.wav");
        auto* page = f.tab (ko ("기본"));
        auto* field = page != nullptr ? child<juce::Label> (*page, [&] (auto& l)
            { return l.getText() == original.file.getFullPathName(); }) : nullptr;
        if (! require (field != nullptr && original.file.copyFileTo (replacement), "audio file field")) return;
        const auto p = f.main->getLocalPoint (field, field->getLocalBounds().getCentre());
        auto& cues = f.document().cues;
        expect (f.drop (p, { replacement.getFullPathName() }) && cues.size() == 1
                && cues.get (0).id == original.id && cues.get (0).file == replacement);
        expect (f.command (CommandIDs::toggleShowMode));
        f.drop (p, { original.file.getFullPathName() });
        expect (cues.size() == 1 && cues.get (0).file == replacement);
    }

    void keyboardPointSelection()
    {
        beginTest ("E5b-14 after M, arrows and Backspace edit only the chosen envelope point");
        InspectorFixture f;
        f.addSound();
        auto& cues = f.document().cues;
        cues.update (0, [] (Cue& c)
        {
            c.audio.envelope.enabled = c.audio.envelope.lockToTrim = true;
            c.audio.envelope.points = { { 0, 1 }, { 0.75, 0.5 }, { 1, 1 } };
        });
        auto* wave = f.waveform();
        if (! require (wave != nullptr, "waveform")) return;
        pointer (*wave, { wave->getWidth() * 0.25f, wave->getHeight() * 0.75f });
        if (! require (f.shortcut ('M', 0) && cues.get (0).audio.slices.size() == 1, "M adds a marker")) return;
        expect (f.shortcut (Key::rightKey, 0) && f.shortcut (Key::rightKey, 0) && f.shortcut (Key::backspaceKey, 0));
        const auto& audio = cues.get (0).audio;
        expect (audio.slices.size() == 1 && audio.envelope.points.size() == 2
                && audio.envelope.points.front().x == 0 && audio.envelope.points.back().x == 1);
    }

    void switchWhileTyping()
    {
        beginTest ("E5b-15 switching rows commits mic, wait, group and fade edits to their original cue once");
        InspectorFixture f;
        auto& doc = f.document();
        auto& cues = doc.cues;
        const auto sound = f.addSound();
        Cue mic, wait, group, fade;
        mic.type = CueType::mic;
        wait.type = CueType::control;
        wait.control.kind = ControlKind::wait;
        group.type = CueType::group;
        group.group.mode = GroupMode::playlist;
        group.group.crossfade = true;
        fade.type = CueType::fade;
        fade.fade.targetId = sound.id;
        for (const auto& cue : { mic, wait, group, fade }) cues.add (cue);
        auto edit = [&] (int row, const char* pageName, const char* label, const char* value)
        {
            const int depth = doc.getHistory().getUndoDepth();
            if (! f.row (row)) return false;
            auto* page = f.tab (ko (pageName));
            if (page == nullptr) return false;
            auto* field = label != nullptr ? labelled<Editor> (*page, ko (label)) : child<Editor> (*page);
            return type (field, value, false) && f.row (0) && doc.getHistory().getUndoDepth() == depth + 1;
        };
        expect (edit (1, "입력", "첫 입력 채널", "4") && cues.get (1).mic.firstInput == 3, "mic input");
        expect (edit (2, "동작", "대기 시간", "7.5") && cues.get (2).control.seconds == 7.5, "wait");
        expect (edit (3, "그룹", nullptr, "8") && cues.get (3).group.crossfadeSeconds == 8, "playlist crossfade");
        expect (edit (4, "페이드", "시간", "3.5") && cues.get (4).fade.durationSeconds == 3.5, "fade duration");

        beginTest ("E5b-15 undo discards pending typing even while the field has focus");
        if (! require (f.row (2), "select wait")) return;
        auto* page = f.tab (ko ("동작"));
        auto* field = page != nullptr ? labelled<Editor> (*page, ko ("대기 시간")) : nullptr;
        if (! require (type (field, "12") && type (field, "19", false), "commit 12 and type 19")) return;
        expect (doc.undo() && f.row (0) && cues.get (2).control.seconds == 7.5 && doc.canRedo());

        beginTest ("E5b-15 a linked playhead change commits the duck level to the cue that was being edited");
        cues.update (0, [] (Cue& c) { c.duck.enabled = true; });
        cues.setLockPlayheadToSelection (true);
        page = f.tab (ko ("트리거"));
        field = page != nullptr ? labelled<Editor> (*page, ko ("레벨 (dB, 음수 = 덕)")) : nullptr;
        if (! require (type (field, "-9", false), "edit duck level")) return;
        const double micLevel = cues.get (1).duck.levelDb;
        cues.setPlayheadIndex (1);
        dispatch();
        expect (cues.getSelectedIndex() == 1 && cues.get (0).duck.levelDb == -9 && cues.get (1).duck.levelDb == micLevel);
    }

    void switchPatchFields()
    {
        beginTest ("E5b-15 patch name and output count survive a row click without Enter");
        InspectorFixture f;
        auto& doc = f.document();
        doc.setPatches ({ AudioPatch::makeDefault ("A"), AudioPatch::makeDefault ("B") });
        f.engine.setPatches (doc.patches);
        f.command (CommandIDs::audioPatches);
        dispatch();
        auto* dialog = Component::getCurrentlyModalComponent();
        auto* list = dialog != nullptr ? child<juce::ListBox> (*dialog) : nullptr;
        if (! require (list != nullptr && type (labelled<Editor> (*dialog, ko ("이름")), "Renamed", false),
                       "edit A")) return;
        pointer (*list, list->getRowPosition (1, true).getCentre().toFloat());
        expect (doc.patches[0].name == "Renamed" && doc.patches[1].name == "B");
        const int count = doc.patches[0].numCueOutputs;
        if (! require (type (labelled<Editor> (*dialog, ko ("큐 출력 개수 (1~128)")), "8", false), "edit B")) return;
        pointer (*list, list->getRowPosition (0, true).getCentre().toFloat());
        expect (doc.patches[0].numCueOutputs == count && doc.patches[1].numCueOutputs == 8);
    }

    void incompleteProperties()
    {
        beginTest ("Review A1 - empty output count on patch switch preserves routing and names");
        {
            InspectorFixture f;
            auto& doc = f.document();
            auto a = AudioPatch::makeDefault ("A");
            a.numCueOutputs = 8;
            a.sanitise();
            a.cueOutputNames.set (7, "Monitor");
            a.setRouting (7, 0, -9);
            doc.setPatches ({ a, AudioPatch::makeDefault ("B") });
            f.engine.setPatches (doc.patches);
            f.command (CommandIDs::audioPatches);
            dispatch();
            auto* dialog = Component::getCurrentlyModalComponent();
            auto* list = dialog != nullptr ? child<juce::ListBox> (*dialog) : nullptr;
            auto* count = dialog != nullptr ? labelled<Editor> (*dialog, ko ("큐 출력 개수 (1~128)")) : nullptr;
            const auto before = doc.patches.front();
            if (! require (list != nullptr && type (count, "", false), "clear the eight-output count")) return;
            pointer (*list, list->getRowPosition (1, true).getCentre().toFloat());
            pointer (*list, list->getRowPosition (0, true).getCentre().toFloat());
            expect (count->getText() == "8" && doc.patches.front() == before, "keep all eight outputs and their settings");
        }

        beginTest ("Review A1 - output count 0 on patch switch preserves routing and names");
        {
            InspectorFixture f;
            auto& doc = f.document();
            auto a = AudioPatch::makeDefault ("A");
            a.numCueOutputs = 10;
            a.sanitise();
            a.cueOutputNames.set (9, "Monitor");
            a.setRouting (9, 0, -9);
            doc.setPatches ({ a, AudioPatch::makeDefault ("B") });
            f.engine.setPatches (doc.patches);
            f.command (CommandIDs::audioPatches);
            dispatch();
            auto* dialog = Component::getCurrentlyModalComponent();
            auto* list = dialog != nullptr ? child<juce::ListBox> (*dialog) : nullptr;
            auto* count = dialog != nullptr ? labelled<Editor> (*dialog, ko ("큐 출력 개수 (1~128)")) : nullptr;
            const auto before = doc.patches.front();
            const int depth = doc.getHistory().getUndoDepth();
            if (! require (list != nullptr && type (count, "0", false), "leave only the 0 of the ten-output count")) return;
            pointer (*list, list->getRowPosition (1, true).getCentre().toFloat());
            pointer (*list, list->getRowPosition (0, true).getCentre().toFloat());
            expect (count->getText() == "10" && doc.patches.front() == before && doc.getHistory().getUndoDepth() == depth,
                    "keep all ten outputs and their settings");
        }

        beginTest ("Review A1 - incomplete cue numbers restore the display without an undo step");
        InspectorFixture f;
        auto& doc = f.document();
        auto& cues = doc.cues;
        const auto music = f.addSound();
        cues.update (0, [] (Cue& c) { c.wallClock.enabled = true; c.wallClock.hour = 17; c.duck.enabled = true; c.duck.levelDb = -9; });
        Cue mic, wait, group, fade;
        mic.type = CueType::mic;
        mic.mic.numInputs = 4;
        mic.levels.resize (4, 2);
        mic.levels.inputDb[3] = -6;
        wait.type = CueType::control;
        wait.control.kind = ControlKind::wait;
        wait.control.seconds = 7.5;
        group.type = CueType::group;
        group.group.mode = GroupMode::playlist;
        group.group.crossfade = true;
        group.group.crossfadeSeconds = 8;
        fade.type = CueType::fade;
        fade.fade.targetId = music.id;
        fade.fade.durationSeconds = 3.5;
        for (const auto& cue : { mic, wait, group, fade }) cues.add (cue);
        auto reject = [&] (Editor* field, const char* invalid, bool enter)
        {
            if (! require (field != nullptr && field->isShowing(), "number editor is visible")) return false;
            const auto previous = field->getText();
            const int depth = doc.getHistory().getUndoDepth();
            const int row = cues.getSelectedIndex();
            if (! require (type (field, invalid, enter), "entered the incomplete value")) return false;
            if (! enter && (! f.row (row == 0 ? 1 : 0) || ! f.row (row))) return false;
            return doc.getHistory().getUndoDepth() == depth && field->getText() == previous;
        };
        if (! require (f.row (0), "select music")) return;
        auto* page = f.tab (ko ("트리거"));
        auto* toggle = page != nullptr ? child<juce::ToggleButton> (*page, [] (auto& t)
            { return t.getButtonText().startsWith (ko ("시간 트리거")); }) : nullptr;
        expect (toggle != nullptr && reject (beside<Editor> (*toggle), "", false) && cues.get (0).wallClock.hour == 17, "blank hour");
        page = f.tab (ko ("트리거")); // switching to a mic and back rebuilds the tabs
        expect (page != nullptr && reject (labelled<Editor> (*page, ko ("레벨 (dB, 음수 = 덕)")), "-", true)
                && cues.get (0).duck.levelDb == -9, "unfinished duck gain");
        page = f.row (1) ? f.tab (ko ("입력")) : nullptr;
        expect (page != nullptr && reject (labelled<Editor> (*page, ko ("채널 수")), "", false)
                && cues.get (1).mic.numInputs == 4 && cues.get (1).levels == mic.levels, "blank mic input count");
        page = f.row (1) ? f.tab (ko ("입력")) : nullptr;
        expect (page != nullptr && reject (labelled<Editor> (*page, ko ("채널 수")), "0", false)
                && cues.get (1).mic.numInputs == 4 && cues.get (1).levels == mic.levels, "zero mic input count");
        page = f.row (2) ? f.tab (ko ("동작")) : nullptr;
        expect (page != nullptr && reject (labelled<Editor> (*page, ko ("대기 시간")), "3x", true)
                && cues.get (2).control.seconds == 7.5, "invalid wait suffix");
        page = f.row (3) ? f.tab (ko ("그룹")) : nullptr;
        expect (page != nullptr && reject (child<Editor> (*page), "2..5", true) && cues.get (3).group.crossfadeSeconds == 8,
                "malformed crossfade");
        page = f.row (4) ? f.tab (ko ("페이드")) : nullptr;
        expect (page != nullptr && reject (labelled<Editor> (*page, ko ("시간")), "1:.", true)
                && cues.get (4).fade.durationSeconds == 3.5, "unfinished fade time");
    }

    void changeStopFade()
    {
        beginTest ("Review A6 - paste levels while playing then stop from the active card");
        {
            InspectorFixture f;
            f.addSound ("Source");
            const auto music = f.addSound ("Live");
            f.document().cues.update (0, [] (Cue& c) { c.fadeOutMs = 5000; });
            if (! require (f.row (0) && f.shortcut ('C') && f.row (1) && f.command (CommandIDs::go), "copy and play")) return;
            f.settle();
            if (! require (f.row (1) && paste (f, true) && f.document().cues.get (1).fadeOutMs == 5000, "paste stop fade")) return;
            f.active().onStopRequested (music.id);
            f.settle();
            auto p = f.position (music.id);
            expect (p && p->fadingOut && p->fadeOutRemainingSeconds > 4.8 && f.renderPeak() > 0.08f, "card uses five seconds");
            f.command (CommandIDs::undo);
            f.settle();
            p = f.position (music.id);
            expect (f.document().cues.get (1).fadeOutMs == 0 && p && p->fadeOutRemainingSeconds > 4.7,
                    "undo does not shorten an already running fade");
        }

        for (const auto& action : { juce::String ("cart"), juce::String ("second trigger"), juce::String ("undo"),
                                    juce::String ("redo"), juce::String ("F") })
        {
            beginTest ("Review A6 - edit stop fade and use " + action);
            InspectorFixture f;
            auto& doc = f.document();
            if (action == "cart") doc.setActiveContainer (doc.addContainer ("Cart", true));
            const auto music = f.addSound();
            doc.cues.update (0, [] (Cue& c) { c.secondTrigger = SecondTriggerAction::stop; });
            doc.settings.fadeOutSeconds = 1;
            auto& controller = ReopenLastProjectTestAccess::controller (*f.main);
            auto* page = f.tab (ko ("기본"));
            auto* field = page != nullptr ? labelled<Editor> (*page, ko ("정지 페이드 (ms)")) : nullptr;
            if (action == "undo" || action == "redo")
            {
                if (! require (type (field, "3000"), "set the initial stop fade")) return;
                if (! require (action == "undo" ? type (field, "0") : f.command (CommandIDs::undo), "start with no fade")) return;
            }
            if (! require (doc.cues.get (0).fadeOutMs == 0 && controller.fire (music.id) == CueController::GoResult::started,
                           "start with zero stop time")) return;
            f.settle();
            if (action == "undo") f.command (CommandIDs::undo);
            else if (action == "redo") f.command (CommandIDs::redo);
            else if (! require (type (field, "3000"), "edit time while playing")) return;
            if (! require (doc.cues.get (0).fadeOutMs == 3000, "three seconds in the document")) return;
            if (action == "cart")
            {
                auto* cart = child<CueCartView> (*f.main);
                if (! require (cart != nullptr && cart->onStop != nullptr, "cart stop")) return;
                cart->onStop (music.id);
            }
            else if (action == "second trigger") controller.fire (music.id);
            else if (action == "F") controller.fadeOutTarget();
            else f.active().onStopRequested (music.id);
            f.settle();
            const auto p = f.position (music.id);
            const double seconds = action == "F" ? 1.0 : 3.0;
            expect (p && p->fadingOut && std::abs (p->fadeOutRemainingSeconds - (seconds - 4096.0 / 44100.0)) < 0.01,
                    "new stop time, except F uses the project setting");
        }
    }

    void undoCurveDrag()
    {
        beginTest ("E5b-25 one undo restores a custom fade curve after a point drag");
        InspectorFixture f;
        auto& doc = f.document();
        Cue fade;
        fade.type = CueType::fade;
        fade.fade.curve.shape = CurveShape::custom;
        fade.fade.curve.points = { { 0, 0 }, { 0.5, 0.5 }, { 1, 1 } };
        doc.cues.add (fade);
        auto* page = f.tab (ko ("커브"));
        auto* editor = page != nullptr ? child<CurveEditor> (*page) : nullptr;
        auto* canvas = editor != nullptr ? editor->getComponentAt (editor->getLocalBounds().getCentre()) : nullptr;
        if (! require (canvas != nullptr && canvas != editor, "curve canvas")) return;
        const auto middle = canvas->getLocalBounds().toFloat().getCentre();
        pointer (*canvas, middle, 1, middle.translated (40, -20));
        expect (doc.cues.get (0).fade.curve.points[1].x > 0.5 && doc.undo() && doc.cues.get (0).fade.curve == fade.fade.curve);
    }

    // On gom's desktop (the release gate) this process is not the foreground one, and a JUCE menu then closes itself at
    // the first event or timer tick it hears more than 10 ms after it opened (PopupMenu checkButtonState). The menu is
    // opened by the button's own callback, not a posted click, and its items (a submenu opens at once) are pressed
    // before any message is dispatched; the caller dispatches once the choice is made.
    static bool menuItem (const juce::String& title)
    {
        auto* menu = Component::getCurrentlyModalComponent();
        if (menu == nullptr) return false;
        for (auto* item : menu->getChildren())
            if (auto* h = item->getAccessibilityHandler(); h != nullptr && h->getTitle().startsWith (title))
                return h->getActions().invoke (juce::AccessibilityActionType::press);
        return false;
    }

    void lockedPlugin()
    {
        beginTest (ko ("audit1212 E5b-26: 쇼 모드에서 슬롯 이름을 더블클릭해도 편집 창이 열리지 않는다"));
        InspectorFixture f;
        f.addSound();
        auto& host = f.engine.getPluginHost();
        juce::OwnedArray<juce::PluginDescription> descriptions;
        if (! require (host.getKnownPlugins().scanAndAddFile (LM_VST3_SHELL, false, descriptions, *host.getVST3Format())
                       && ! descriptions.isEmpty(), "scan the test VST3 shell")) return;
        auto* page = f.tab (ko ("플러그인"));
        auto* strip = page != nullptr ? child<PluginChainComponent> (*page) : nullptr;
        auto* add = strip != nullptr ? child<juce::TextButton> (*page, [] (auto& b) { return b.getButtonText() == ko ("+ 플러그인"); })
                                     : nullptr;
        if (! require (add != nullptr && add->isEnabled() && add->onClick != nullptr, "open add menu")) return;
        add->onClick();
        const bool chosen = menuItem (descriptions[0]->manufacturerName) && menuItem (descriptions[0]->name);
        dispatch();
        if (! require (chosen, "select the fixture effect from the menu")) return;
        auto* chain = strip->getChain();
        if (! require (chain != nullptr && chain->getNumSlots() == 1 && ! chain->getSlot (0).isMissing(), "live slot")) return;
        auto* plugin = chain->getSlot (0).plugin.get();
        auto window = [plugin]() -> PluginEditorWindow*
        {
            auto& desktop = juce::Desktop::getInstance();
            for (int i = 0; i < desktop.getNumComponents(); ++i)
                if (auto* w = dynamic_cast<PluginEditorWindow*> (desktop.getComponent (i)); w && &w->getPlugin() == plugin)
                    return w;
            return nullptr;
        };
        if (! require (window() != nullptr, "adding opened the editor")) return;
        window()->closeButtonPressed();
        dispatch();
        if (! require (window() == nullptr && f.command (CommandIDs::toggleShowMode), "close then switch to show mode")) return;
        dispatch();
        auto* edit = child<juce::TextButton> (*strip, [] (auto& b) { return b.getButtonText() == ko ("편집"); });
        auto* label = child<juce::Label> (*strip, [&] (auto& l) { return l.getText() == plugin->getName(); });
        if (! require (edit != nullptr && ! edit->isEnabled() && label != nullptr && window() == nullptr,
                       "editor closed, edit button disabled")) return;
        const auto centre = label->getLocalBounds().getCentre();
        if (! require (f.main->getComponentAt (f.main->getLocalPoint (label, centre)) == label->getParentComponent(),
                       "slot receives clicks at name")) return;
        pointer (*label, centre.toFloat(), 2);

        auto* opened = window();
        const bool reopened = opened != nullptr;
        auto trace = plugin->getName() + ", Edit disabled, windows 0 -> " + juce::String (reopened ? 1 : 0);
        if (opened != nullptr)
        {
            if (auto* slider = child<juce::Slider> (*opened); slider && slider->isEnabled() && slider->isShowing()
                && ! plugin->getParameters().isEmpty())
            {
                auto* parameter = plugin->getParameters()[0];
                const auto before = parameter->getValue();
                const auto y = slider->getHeight() * 0.5f;
                pointer (*slider, { slider->getPositionOfValue (before), y }, 1,
                         Point { slider->getPositionOfValue (0.75), y });
                trace += ", parameter " + juce::String (before, 3) + " -> " + juce::String (parameter->getValue(), 3);
            }
            opened->closeButtonPressed();
            dispatch();
        }
        logMessage (trace);
        expect (! reopened, "no editor in show mode");
    }
};

static Audit1212E5bTests audit1212E5bTests;
}
}
