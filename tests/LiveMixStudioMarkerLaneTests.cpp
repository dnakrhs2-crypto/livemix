// 레코딩 window: the markers in their lane under the ruler (gom 2026-12-17 "라이브믹스 레코딩에 마커 기능 넣어줘 마커
// 클릭하면 해당 구간으로 이동할 수 있고 마커 추출하면 타임라인으로 이쁘게 정리돼서 txt 파일로"). The model, its undo
// and the txt's lines are LiveMix Studio markers'; here, what the window does with them.
#include "../livemix/src/ui/MainComponent.h"
#include "../livemix/src/ui/studio/StudioMenuItem.h"
#include "../livemix/src/ui/studio/StudioStyle.h"
#include "../livemix/src/ui/studio/StudioTimeline.h"
#include "../livemix/src/ui/studio/StudioToolbar.h"
#include "../livemix/src/ui/studio/StudioWindow.h"
#include "studio/StudioController.h"
#include "livemix017/r5/RecorderChecks.h"
#include <cmath>
#include <functional>
#include <windows.h>
#include <imm.h>

namespace gocue::tests::studioMarkerLane
{
namespace
{
using namespace livemix;
using namespace livemix::studio;
using Spot = juce::Point<float>;
constexpr int rate = 48000;

juce::MouseEvent mouse (juce::Component& target, Spot position, Spot down, int modifiers, bool dragged, int clicks = 1)
{
    const auto now = juce::Time::getCurrentTime();
    return { juce::Desktop::getInstance().getMainMouseSource(), position, juce::ModifierKeys (modifiers),
             1.0f, 0, 0, 0, 0, &target, &target, now, down, now, clicks, dragged };
}

void gesture (juce::Component& target, Spot down, std::initializer_list<Spot> path = {})
{
    const int pressed = juce::ModifierKeys::leftButtonModifier;
    target.mouseDown (mouse (target, down, down, pressed, false));
    auto last = down;
    for (auto spot : path)
    {
        target.mouseDrag (mouse (target, spot, down, pressed, true));
        last = spot;
    }
    target.mouseUp (mouse (target, last, down, 0, path.size() != 0));
}

juce::Component* findDeep (juce::Component& root, const juce::String& id)
{
    if (root.getComponentID() == id)
        return &root;
    for (auto* child : root.getChildren())
        if (auto* found = findDeep (*child, id))
            return found;
    return nullptr;
}

template <typename Wanted>
Wanted* findOfType (juce::Component& root)
{
    if (auto* found = dynamic_cast<Wanted*> (&root))
        return found;
    for (auto* child : root.getChildren())
        if (auto* found = findOfType<Wanted> (*child))
            return found;
    return nullptr;
}

bool pumpUntil (const std::function<bool()>& done)
{
    return recording::checks::waitFor ([&]
    {
        MSG msg {};
        while (PeekMessageW (&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage (&msg);
            DispatchMessageW (&msg);
        }
        return done();
    });
}

/** The Windows dialog of this process titled 'title': its file name box read into 'picked', then its OK (Enter). */
bool acceptDialog (const juce::String& title, juce::String& picked)
{
    bool acted = false;
    int tries = 0;
    return pumpUntil ([&]
    {
        if (! acted)
            if (const auto dialog = FindWindowW (L"#32770", title.toWideCharPointer()))
            {
                DWORD pid = 0;
                GetWindowThreadProcessId (dialog, &pid);
                if (pid == GetCurrentProcessId())
                {
                    HWND edit = nullptr;
                    EnumChildWindows (dialog, [] (HWND h, LPARAM found) -> BOOL
                    {
                        wchar_t own[64] {}, parent[64] {};
                        GetClassNameW (h, own, 64);
                        GetClassNameW (GetParent (h), parent, 64);
                        if (juce::String (own) != "Edit" || (juce::String (parent) != "ComboBox" && juce::String (parent) != "ComboBoxEx32"))
                            return TRUE;
                        *reinterpret_cast<HWND*> (found) = h;
                        return FALSE;
                    }, (LPARAM) &edit);
                    wchar_t text[512] {};
                    if (edit != nullptr) GetWindowTextW (edit, text, 512);
                    picked = juce::String (text);
                    if (picked.isNotEmpty() || ++tries >= 40)
                        acted = PostMessageW (dialog, WM_COMMAND, IDOK, 0) != FALSE;
                }
            }
        return acted && juce::Component::getCurrentlyModalComponent() == nullptr;
    });
}

/** The popup menu showing: its n-th item picked as the keyboard does (down n times, Enter). */
bool pickFromMenu (int n)
{
    auto* menu = juce::Component::getCurrentlyModalComponent();
    if (menu == nullptr)
        return false;
    for (int i = 0; i < n; ++i)
        menu->keyPressed (juce::KeyPress (juce::KeyPress::downKey));
    return menu->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));
}
} // namespace

class StudioMarkerLaneTests final : public juce::UnitTest
{
public:
    StudioMarkerLaneTests() : UnitTest ("LiveMix Studio marker lane", "LiveMix") {}

    void runTest() override
    {
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path);
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine engine ("Local\\LiveMix.Studio.MarkerLane." + juce::Uuid().toString());
        MixDocument doc (engine);
        engine.prepare (rate, 64);
        doc.applyToEngine();
        const auto mic = doc.addChannel();
        livemix::MainComponent main (doc, settings);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        const auto folder = temp.path.getChildFile ("Markers");
        beginTest ("the 레코딩 window opens with the marker lane's +, the name field and 마커 추출");   // before any expect: run alone, a check before the first beginTest has no result to go to
        expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
        window.open (&main);
        auto& content = *window.getContentComponent();
        auto* timeline = dynamic_cast<StudioTimeline*> (content.findChildWithID ("studio-timeline"));
        auto* add = dynamic_cast<juce::Button*> (findDeep (content, "studio-marker-add"));
        auto* exportItem = dynamic_cast<StudioMenuItem*> (findDeep (content, "studio-menu-marker-export"));
        auto* importItem = dynamic_cast<StudioMenuItem*> (findDeep (content, "studio-menu-import"));
        auto* toolbar = findOfType<StudioToolbar> (content);
        auto* field = dynamic_cast<juce::TextEditor*> (findDeep (content, "studio-marker-name"));
        expect (timeline && add && exportItem && importItem && toolbar && field && window.isVisible());
        if (! (timeline && add && exportItem && importItem && toolbar && field))
            return;

        const auto at = [] (double seconds) { return (Frames) std::llround (seconds * rate); };
        const auto markers = [&] { return c.getSession().markers; };
        const auto find = [&] (const juce::Uuid& id) -> const Marker*
        {
            for (const auto& m : c.getSession().markers)
                if (m.id == id) return &m;
            return nullptr;
        };
        const auto x = [&] (Frames f)
        {
            return (float) (((double) f / rate - timeline->getStart()) * timeline->getPixelsPerSecond());
        };
        const float laneY = (float) look::rulerHeight + (float) look::markerHeight * 0.5f;
        const auto key = [] (int code) { return juce::KeyPress (code); };
        const auto named = [&] { return pumpUntil ([&] { return ! timeline->isNamingMarker() && ! field->isVisible(); }); };
        juce::AudioBuffer<float> out (2, 64);
        const auto render = [&] { engine.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64); };

        beginTest ("the marker lane sits between the ruler and the tracks; 마커 추출 is the menu bar's item right after 오디오 불러오기");
        expectEquals (timeline->laneTop (0), look::topHeight);
        expect (exportItem->isVisible() && exportItem->getX() == importItem->getRight() && exportItem->getY() == importItem->getY());
        expect (exportItem->getTitle() == tr ("마커 추출") && add->getTitle() == tr ("마커 추가"));

        beginTest ("stopped, + names the new marker in place at the playhead: Enter keeps the name typed, Esc drops it");
        c.setPlayhead (at (3.0));
        add->onClick();
        expect (timeline->isNamingMarker() && field->isVisible() && markers().empty());
        expectEquals (field->getText(), trf ("마커 {0}", juce::String (1)));
        expectEquals (field->getHighlightedRegion().getLength(), field->getText().length());   // typing replaces it
        expect (std::abs (field->getX() - (juce::roundToInt (x (at (3.0))) + 5)) <= 1, "the field starts at the diamond");
        // the window keeps the IME off for its keys (R, Space...): the field turns it on so a Korean name can be typed
        const auto imeOn = [&]
        {
            auto* p = window.getPeer();
            if (p == nullptr) return false;
            const auto w = static_cast<HWND> (p->getNativeHandle());
            const auto context = ImmGetContext (w);
            if (context != nullptr) ImmReleaseContext (w, context);
            return context != nullptr;
        };
        expect (pumpUntil ([&] { return field->hasKeyboardFocus (false); }) && imeOn(), "a Korean name can be typed");
        field->setText (juce::String::fromUTF8 ("오프닝"), false);
        expect (field->keyPressed (key (juce::KeyPress::returnKey)) && named());
        expect (pumpUntil ([&] { return ! imeOn(); }), "the window's keys are keys again");
        expect (markers().size() == 1 && markers()[0].name == juce::String::fromUTF8 ("오프닝") && markers()[0].position == at (3.0));
        c.setPlayhead (at (19.5));
        add->onClick();
        expect (timeline->isNamingMarker() && field->keyPressed (key (juce::KeyPress::escapeKey)) && named());
        expectEquals ((int) markers().size(), 1);
        add->onClick();   // a name cleared: 마커 N
        field->setText ({}, false);
        expect (field->keyPressed (key (juce::KeyPress::returnKey)) && named());
        expect (markers().size() == 2 && markers()[1].name == trf ("마커 {0}", juce::String (2)) && markers()[1].position == at (19.5));
        expect (c.undo() && markers().size() == 1, "one undo step takes it back");

        beginTest ("playing or recording, + and the number pad's Enter put 마커 N where it is heard at once; the main Enter still goes to the start");
        auto* peer = window.getPeer();
        expect (peer != nullptr);
        if (peer == nullptr) return;
        const auto hwnd = static_cast<HWND> (peer->getNativeHandle());
        const auto pressReturn = [&] (bool numberPad)
        {
            MSG msg {};
            const LPARAM flags = 1 | (numberPad ? (LPARAM) 1 << 24 : 0);
            return PostMessageW (hwnd, WM_KEYDOWN, VK_RETURN, flags) && PeekMessageW (&msg, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE)
                   && content.keyPressed (key (juce::KeyPress::returnKey));
        };
        c.setPlayhead (at (10.0));
        c.togglePlay();
        render();
        render();
        expect (c.isPlaying());
        add->onClick();
        expect (! timeline->isNamingMarker() && markers().size() == 2 && markers()[1].position >= at (10.0) && c.isPlaying());
        expect (pressReturn (true) && ! timeline->isNamingMarker() && markers().size() == 3 && c.isPlaying());
        expect (pressReturn (false) && ! c.isPlaying() && c.getPlayhead() == 0 && markers().size() == 3);
        c.setPlayhead (at (5.0));
        c.setRecArm (mic, true);
        expect (c.record().isEmpty() && c.isRecording());
        render();
        render();
        expect (pressReturn (true) && c.isRecording() && markers().size() == 4);
        add->onClick();
        expect (! timeline->isNamingMarker() && c.isRecording() && markers().size() == 5);
        const auto whileRecording = c.getMarkerTimeline();   // the first take's region begins where the take does
        c.stop();
        expect (! c.isRecording() && markers().size() == 5);
        expectEquals (c.getMarkerTimeline(), whileRecording, "마커 추출 during the take gives the times it gives after 정지");
        c.setRecArm (mic, false);
        expect (pressReturn (true) && timeline->isNamingMarker(), "stopped, the number pad's Enter names it first, as + does");
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named() && markers().size() == 5);

        // three markers to work with, the view at the start
        for (const auto& m : markers())
            c.removeMarker (m.id);
        const auto opening = c.addMarker (at (3.0), juce::String::fromUTF8 ("오프닝"));
        const auto story = c.addMarker (at (19.5), juce::String::fromUTF8 ("첫 번째 사연"));
        const auto ad = c.addMarker (at (41.0), juce::String::fromUTF8 ("광고"));
        expect (markers().size() == 3 && find (opening) && find (story) && find (ad));
        timeline->setStart (0.0);

        beginTest ("a click on a marker, its diamond or its band, puts the playhead there; playing, it plays on from there");
        c.setPlayhead (0);
        gesture (*timeline, { x (at (19.5)), laneY });
        expectEquals (c.getPlayhead(), at (19.5));
        c.setPlayhead (0);
        gesture (*timeline, { x (at (19.5)) + 60.0f, laneY });
        expectEquals (c.getPlayhead(), at (19.5));
        gesture (*timeline, { x (at (1.0)), laneY });   // the lane's empty part: as the ruler
        expect (c.getPlayhead() > 0 && c.getPlayhead() < at (3.0));
        c.togglePlay();
        render();
        gesture (*timeline, { x (at (41.0)), laneY });
        render();
        expect (c.isPlaying() && c.getPlayhead() >= at (41.0) && c.getPlayhead() < at (42.0));
        c.togglePlay();
        expect (! c.isPlaying());

        beginTest ("a drag moves a marker (one undo step), a few pixels stay a click; dragged off the lane up or down it goes");
        c.setPlayhead (0);
        gesture (*timeline, { x (at (41.0)), laneY }, { { x (at (41.0)) + 2.0f, laneY } });
        expect (find (ad) && find (ad)->position == at (41.0) && c.getPlayhead() == at (41.0));
        gesture (*timeline, { x (at (41.0)), laneY }, { { x (at (41.0)) + 20.0f, laneY + 4.0f }, { x (at (41.0)) + 50.0f, laneY } });
        const auto movedTo = find (ad) ? find (ad)->position : -1;
        expect (std::abs ((double) (movedTo - at (41.0)) - 50.0 / timeline->getPixelsPerSecond() * rate) <= rate * 0.2,
                "50 px on: " + juce::String (movedTo));
        expect (c.undo() && find (ad) && find (ad)->position == at (41.0));
        gesture (*timeline, { x (at (41.0)), laneY }, { { x (at (41.0)), laneY - 30.0f } });
        expect (find (ad) == nullptr && markers().size() == 2);
        expect (c.undo() && find (ad) && find (ad)->position == at (41.0));
        gesture (*timeline, { x (at (41.0)), laneY }, { { x (at (41.0)) + 30.0f, laneY + 50.0f } });
        expect (find (ad) == nullptr);
        expect (c.undo() && find (ad) != nullptr);
        gesture (*timeline, { x (at (41.0)), laneY }, { { x (at (41.0)) + 30.0f, laneY + 50.0f }, { x (at (41.0)) + 30.0f, laneY } });
        expect (find (ad) && std::abs ((double) (find (ad)->position - at (44.0))) <= rate * 0.2, "brought back to the lane: moved");
        expect (c.undo() && find (ad) && find (ad)->position == at (41.0));

        beginTest ("a double click names a marker in place: Esc leaves it, Enter keeps the new name, spaces only keep the old one");
        const Spot onAd { x (at (41.0)), laneY };
        timeline->mouseDoubleClick (mouse (*timeline, onAd, onAd, 0, false, 2));
        expect (timeline->isNamingMarker() && field->isVisible() && field->getText() == juce::String::fromUTF8 ("광고"));
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named() && find (ad)->name == juce::String::fromUTF8 ("광고"));
        timeline->mouseDoubleClick (mouse (*timeline, onAd, onAd, 0, false, 2));
        field->setText (juce::String::fromUTF8 ("중간 광고"), false);
        expect (field->keyPressed (key (juce::KeyPress::returnKey)) && named());
        expect (find (ad) && find (ad)->name == juce::String::fromUTF8 ("중간 광고"));
        expect (c.undo() && find (ad)->name == juce::String::fromUTF8 ("광고"));
        timeline->mouseDoubleClick (mouse (*timeline, onAd, onAd, 0, false, 2));
        field->setText ("   ", false);
        expect (field->keyPressed (key (juce::KeyPress::returnKey)) && named() && find (ad)->name == juce::String::fromUTF8 ("광고"));

        beginTest ("+ while a name is typed keeps that one and names the next");
        c.setPlayhead (at (60.0));
        add->onClick();
        field->setText (juce::String::fromUTF8 ("마무리"), false);
        c.setPlayhead (at (70.0));
        add->onClick();
        expect (markers().size() == 4 && timeline->isNamingMarker() && field->isVisible());
        expectEquals (field->getText(), trf ("마커 {0}", juce::String (5)));
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named() && markers().size() == 4);
        expect (markers().back().name == juce::String::fromUTF8 ("마무리") && markers().back().position == at (60.0));
        expect (c.undo() && markers().size() == 3);

        beginTest ("a name being typed is kept by a click anywhere else - the ruler, a button - and the window's keys work again");
        const int pressed = juce::ModifierKeys::leftButtonModifier;
        const auto typeName = [&] (const char* name)
        {
            c.setPlayhead (at (60.0));
            add->onClick();
            field->setText (juce::String::fromUTF8 (name), false);
            return timeline->isNamingMarker() && pumpUntil ([&] { return field->hasKeyboardFocus (false); });
        };
        const auto keptAs = [&] (const char* name)
        {
            return named() && markers().size() == 4 && markers().back().name == juce::String::fromUTF8 (name)
                   && markers().back().position == at (60.0);
        };
        const auto windowKeys = [&] { return pumpUntil ([&] { return content.hasKeyboardFocus (false); }); };
        const auto pumpFor = [&] (int ms)
        {
            const auto until = juce::Time::getMillisecondCounter() + (juce::uint32) ms;
            pumpUntil ([until] { return juce::Time::getMillisecondCounter() >= until; });
        };
        expect (typeName ("마무리"));
        gesture (*timeline, { x (at (30.0)), (float) look::rulerHeight * 0.5f });
        expect (keptAs ("마무리"), "kept by a click on the ruler");
        expect (windowKeys(), "Space, R and the rest go to the window again, not into the name");
        expect (c.undo() && markers().size() == 3);
        auto* play = dynamic_cast<juce::Button*> (findDeep (content, "studio-play"));
        expect (play != nullptr && typeName ("마무리"));
        if (play != nullptr)
        {
            // through the window, as a real click comes: no button takes the keyboard, so the click alone keeps the name
            const auto spot = window.getLocalPoint (play, play->getLocalBounds().getCentre().toFloat());
            const auto now = juce::Time::currentTimeMillis();
            peer->handleMouseEvent (juce::MouseInputSource::InputSourceType::mouse, spot, juce::ModifierKeys (pressed),
                                    juce::MouseInputSource::defaultPressure, juce::MouseInputSource::defaultOrientation, now);
            peer->handleMouseEvent (juce::MouseInputSource::InputSourceType::mouse, spot, juce::ModifierKeys(),
                                    juce::MouseInputSource::defaultPressure, juce::MouseInputSource::defaultOrientation, now + 40);
            render();
            expect (keptAs ("마무리") && c.isPlaying(), "kept by ▶, which plays");
            expect (windowKeys());
            c.togglePlay();
            expect (! c.isPlaying());
        }
        expect (c.undo() && markers().size() == 3);

        beginTest ("a name being typed as the window loses the keyboard (Alt+Tab) is kept; back in the window, its keys work at once");
        expect (typeName ("엔딩"));
        peer->handleFocusLoss();
        expect (keptAs ("엔딩"));
        peer->handleFocusGain();
        expect (windowKeys(), "no click needed first");
        expect (c.undo() && markers().size() == 3);

        beginTest ("playing, a double click on a marker plays on from it once - the second click no new start - and names it");
        timeline->setStart (0.0);
        const Spot adNow { x (at (41.0)), laneY };
        const auto click = [&] (Spot spot, int clicks)
        {
            timeline->mouseDown (mouse (*timeline, spot, spot, pressed, false, clicks));
            timeline->mouseUp (mouse (*timeline, spot, spot, 0, false, clicks));
        };
        c.setPlayhead (0);
        c.togglePlay();
        render();
        click (adNow, 1);
        for (int i = 0; i < 4; ++i)
            render();
        const auto heard = c.getPlayhead();
        expect (c.isPlaying() && heard > at (41.0) && heard < at (42.0));
        click (adNow, 2);
        timeline->mouseDoubleClick (mouse (*timeline, adNow, adNow, 0, false, 2));
        render();
        expect (c.getPlayhead() > heard, "not started again from the marker: " + juce::String (c.getPlayhead() - at (41.0)));
        expect (timeline->isNamingMarker() && field->getText() == juce::String::fromUTF8 ("광고"));
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named());
        c.togglePlay();
        expect (! c.isPlaying());

        beginTest ("playing, a marker held keeps the view still; let go, it lands where it was dropped and the view pages on");
        timeline->setStart (0.0);
        const auto edge = timeline->visibleSeconds();
        c.setPlayhead (at (edge - 0.2));
        c.togglePlay();
        render();
        const Spot onStory { x (at (19.5)), laneY }, dropped { x (at (19.5)) + 30.0f, laneY };
        timeline->mouseDown (mouse (*timeline, onStory, onStory, pressed, false));
        timeline->mouseDrag (mouse (*timeline, dropped, onStory, pressed, true));
        for (int i = 0; i < 600 && c.getPlayhead() < at (edge + 0.3); ++i)
            render();
        pumpFor (300);   // the window's timer: where it pages on, playing
        expect (c.getPlayhead() > at (edge) && timeline->getStart() == 0.0, "the view stays while a marker is held");
        timeline->mouseDrag (mouse (*timeline, dropped, onStory, pressed, true));   // a hand is never quite still
        timeline->mouseUp (mouse (*timeline, dropped, onStory, 0, true));
        const auto landed = find (story) ? find (story)->position : -1;
        expect (std::abs ((double) (landed - at (19.5)) - 30.0 / timeline->getPixelsPerSecond() * rate) <= rate * 0.2,
                "30 px on, not a page more: " + juce::String (landed));
        pumpFor (300);
        expect (timeline->getStart() > 0.0, "let go, the view follows the playhead again");
        c.togglePlay();
        expect (! c.isPlaying() && c.undo() && find (story) && find (story)->position == at (19.5));
        timeline->setStart (0.0);

        beginTest ("stopped on a marker, + names that one (none hidden under it); a press goes to the nearer of two diamonds; a tip names it whole");
        c.setPlayhead (at (19.5));
        add->onClick();
        expect (timeline->isNamingMarker() && field->getText() == juce::String::fromUTF8 ("첫 번째 사연"));
        field->setText (juce::String::fromUTF8 ("첫 사연"), false);
        expect (field->keyPressed (key (juce::KeyPress::returnKey)) && named() && markers().size() == 3);
        expect (find (story) && find (story)->name == juce::String::fromUTF8 ("첫 사연") && c.undo());
        expect (find (story) && find (story)->name == juce::String::fromUTF8 ("첫 번째 사연"));
        const auto nearAd = c.addMarker (at (41.0) + (Frames) std::llround (4.0 / timeline->getPixelsPerSecond() * rate),
                                        juce::String::fromUTF8 ("광고 끝"));
        c.setPlayhead (0);
        gesture (*timeline, { x (at (41.0)), laneY });
        expectEquals (c.getPlayhead(), at (41.0));
        const int bandX = juce::roundToInt (x (at (19.5))) + 40;
        expectEquals (timeline->markerTipAt ({ bandX, (int) laneY }), juce::String::fromUTF8 ("첫 번째 사연"));
        expect (timeline->markerTipAt ({ bandX, look::topHeight + 20 }).isEmpty(), "none over the tracks");
        expect (c.undo() && find (nearAd) == nullptr && markers().size() == 3);

        beginTest ("a marker past the audio stays in reach; named near the view's end, its field sits before the diamond, at most half the lane");
        const auto ending = c.addMarker (at (400.0), juce::String::fromUTF8 ("엔딩"));
        c.setPlayhead (0);
        timeline->setStart (1.0e6);
        expect (x (at (400.0)) >= 0.0f && x (at (400.0)) < (float) timeline->getWidth(), "scrolled to it: " + juce::String (x (at (400.0))));
        timeline->setStart (400.0 - (timeline->getWidth() - 60) / timeline->getPixelsPerSecond());
        const Spot onEnding { x (at (400.0)), laneY };
        timeline->mouseDoubleClick (mouse (*timeline, onEnding, onEnding, 0, false, 2));
        expect (timeline->isNamingMarker() && field->getText() == juce::String::fromUTF8 ("엔딩"));
        const int diamond = juce::roundToInt (onEnding.x);
        expect (field->getRight() <= diamond - 4 && field->getX() >= 0, "before its diamond: " + field->getBounds().toString());
        field->setText (juce::String::repeatedString (juce::String::fromUTF8 ("아주 긴 마커 이름 "), 12), false);
        expect (field->getWidth() <= juce::jmax (160, timeline->getWidth() / 2) && field->getRight() <= diamond - 4,
                "a long name scrolls inside: " + field->getBounds().toString());
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named());
        expect (c.undo() && find (ending) == nullptr && markers().size() == 3);
        timeline->setStart (0.0);

        beginTest ("a right-click offers 이름 바꾸기 and 삭제");
        // The menu opens inside the mouse-down. On gom's desktop (the release gate) this process is not the foreground
        // one, and a JUCE menu then closes itself at the first event or timer tick it hears more than 10 ms after it
        // opened (PopupMenu checkButtonState): it is looked for, and its item picked, before any message is dispatched.
        const auto rightClick = [&] (Spot spot)
        {
            timeline->mouseDown (mouse (*timeline, spot, spot, juce::ModifierKeys::rightButtonModifier, false));
            timeline->mouseUp (mouse (*timeline, spot, spot, 0, false));
            return juce::Component::getCurrentlyModalComponent() != nullptr;
        };
        expect (rightClick (onAd) && pickFromMenu (2));
        expect (pumpUntil ([&] { return find (ad) == nullptr; }));
        expect (c.undo() && find (ad) != nullptr);
        expect (rightClick (onAd) && pickFromMenu (1));
        expect (pumpUntil ([&] { return timeline->isNamingMarker(); }) && field->getText() == juce::String::fromUTF8 ("광고"));
        expect (field->keyPressed (key (juce::KeyPress::escapeKey)) && named());

        beginTest ("마커 추출 writes the timeline txt where the dialog says, '<session> 타임라인.txt' offered first; none to write, a warning");
        const auto kept = markers();
        for (const auto& m : kept)
            c.removeMarker (m.id);
        exportItem->onClick();
        expect (juce::Component::getCurrentlyModalComponent() == nullptr && toolbar->getMessage() == tr ("추출할 마커가 없습니다."));
        for (int i = 0; i < (int) kept.size(); ++i)
            expect (c.undo());
        expectEquals ((int) markers().size(), 3);
        const auto file = c.getMarkerTimelineFile();
        expect (file.getParentDirectory() == c.getFile().getParentDirectory() && ! file.exists());
        // a name typed and not yet kept with Enter goes into the txt as it reads
        timeline->mouseDoubleClick (mouse (*timeline, onAd, onAd, 0, false, 2));
        field->setText (juce::String::fromUTF8 ("중간 광고"), false);
        exportItem->onClick();
        expect (! timeline->isNamingMarker() && find (ad) && find (ad)->name == juce::String::fromUTF8 ("중간 광고"));
        juce::String picked;
        expect (acceptDialog (tr ("마커 추출"), picked));
        expect (picked.startsWith (trf ("{0} 타임라인", c.getDisplayName())), picked);
        expect (pumpUntil ([&] { return file.existsAsFile(); }));
        juce::MemoryBlock bytes;
        expect (file.loadFileAsData (bytes) && bytes.getSize() > 3);
        const auto* data = static_cast<const juce::uint8*> (bytes.getData());
        expect (! (data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf), "no byte order mark");
        expectEquals (juce::String::fromUTF8 (static_cast<const char*> (bytes.getData()), (int) bytes.getSize()), c.getMarkerTimeline());
        // the times count from the session's first region, as its exported audio does: the take begun at 0:05 above
        Frames first = -1;
        for (const auto& track : c.getSession().tracks)
            for (const auto& clip : track.clips)
                if (first < 0 || clip.position < first) first = clip.position;
        expectEquals (first, at (5.0));
        expectEquals (c.getMarkerTimeline(), juce::String::fromUTF8 ("00:00 : 오프닝\r\n00:14 : 첫 번째 사연\r\n00:36 : 중간 광고\r\n"));
        expectEquals (toolbar->getMessage(), trf ("마커 {0}개를 추출했습니다: {1}", juce::String (3), file.getFullPathName()));

        beginTest ("closing the window while a name is typed keeps the name: the session file is saved with it");
        timeline->mouseDoubleClick (mouse (*timeline, onStory, onStory, 0, false, 2));
        field->setText (juce::String::fromUTF8 ("첫 사연"), false);
        window.closeButtonPressed();
        expect (pumpUntil ([&] { return ! window.isVisible(); }));
        expect (find (story) && find (story)->name == juce::String::fromUTF8 ("첫 사연") && ! c.isDirty());
        expect (c.getFile().loadFileAsString().contains (juce::String::fromUTF8 ("첫 사연")), "in the saved session");
    }
};

static StudioMarkerLaneTests studioMarkerLaneTests;
} // namespace gocue::tests::studioMarkerLane
