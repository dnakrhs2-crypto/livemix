#include "../livemix/src/ui/MainComponent.h"
#include "../livemix/src/ui/LiveMixLookAndFeel.h"
#include "../livemix/src/ui/studio/StudioButtons.h"
#include "../livemix/src/ui/studio/StudioToolbar.h"
#include "../livemix/src/ui/studio/StudioTrackHeaders.h"
#include "../livemix/src/ui/studio/StudioWindow.h"
#include "../livemix/src/ui/studio/StudioStyle.h"
#include "../livemix/src/ui/studio/StudioText.h"
#include "studio/StudioAudio.h"
#include "livemix017/r5/RecorderChecks.h"
#include <windows.h>
#include <imm.h>

namespace gocue::tests
{
namespace
{
using namespace livemix;
using namespace livemix::studio;
using Point = juce::Point<float>;
constexpr int rate = 48000;
constexpr int ctrl = juce::ModifierKeys::ctrlModifier, shift = juce::ModifierKeys::shiftModifier;

Clip makeTake (const juce::File& folder, const juce::String& stem, int channels)
{
    Clip c;
    c.name = stem;
    c.file = folder.getChildFile (stem + ".wav");
    c.fileChannels = channels;
    c.fileLength = c.length = 20 * rate;
    audio::WaveWriter writer;
    std::vector<float> left (20 * rate, 0.25f), right (20 * rate, -0.5f);
    if (! writer.open (c.file, rate, channels) || ! writer.write (left.data(), right.data(), 20 * rate) || ! writer.close())
        throw std::runtime_error ("could not write studio fixture WAV");
    return c;
}

/** No input method on the window: with Korean input on 한 it would take G / H / R into a syllable before the window
    saw the key (gom 2026-12-10 "한영 상태에서도 확대 축소"). */
bool inputMethodOff (juce::Component& window)
{
    auto* peer = window.getPeer();
    if (peer == nullptr)
        return false;
    const auto hwnd = static_cast<HWND> (peer->getNativeHandle());
    const auto context = ImmGetContext (hwnd);
    if (context != nullptr)
        ImmReleaseContext (hwnd, context);
    return context == nullptr;
}

juce::MouseEvent mouse (juce::Component& target, Point position, Point down, int modifiers, bool dragged)
{
    const auto now = juce::Time::getCurrentTime();
    return { juce::Desktop::getInstance().getMainMouseSource(), position, juce::ModifierKeys (modifiers),
             1.0f, 0, 0, 0, 0, &target, &target, now, down, now, 1, dragged };
}

void gesture (juce::Component& target, Point down, std::initializer_list<Point> path = {}, int modifiers = 0)
{
    const auto pressed = modifiers | juce::ModifierKeys::leftButtonModifier;
    target.mouseDown (mouse (target, down, down, pressed, false));
    auto last = down;
    for (auto point : path)
    {
        target.mouseDrag (mouse (target, point, down, pressed, true));
        last = point;
    }
    target.mouseUp (mouse (target, last, down, modifiers, path.size() != 0));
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

/** A menu's items as they read: '* ' when ticked, ' >' with a submenu, ' (off)' when greyed; no separators. */
juce::StringArray menuItems (const juce::PopupMenu& menu)
{
    juce::StringArray items;
    for (juce::PopupMenu::MenuItemIterator it (menu); it.next();)
    {
        const auto& item = it.getItem();
        if (! item.isSeparator)
            items.add (juce::String (item.isTicked ? "* " : "") + item.text + (item.subMenu != nullptr ? " >" : "")
                       + (item.isEnabled ? "" : " (off)"));
    }
    return items;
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

/** The Windows dialog of this process titled 'title', given to 'act' once it shows until 'act' did its part (closed
    it); true then, with nothing modal left. */
bool withDialog (const juce::String& title, const std::function<bool (HWND)>& act)
{
    bool acted = false;
    return pumpUntil ([&]
    {
        if (! acted)
            if (const auto dialog = FindWindowW (L"#32770", title.toWideCharPointer()))
            {
                DWORD pid = 0;
                GetWindowThreadProcessId (dialog, &pid);
                if (pid == GetCurrentProcessId()) acted = act (dialog);
            }
        return acted && juce::Component::getCurrentlyModalComponent() == nullptr;
    });
}

bool cancelDialog (const juce::String& title)
{
    return withDialog (title, [] (HWND dialog) { return PostMessageW (dialog, WM_CLOSE, 0, 0) != FALSE; });
}

bool cancelFolderChooser() { return cancelDialog (tr ("레코딩 저장 경로")); }

/** An open dialog's file name box (the Edit in its combo box). */
juce::String fileNameIn (HWND dialog)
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
    return juce::String (text);
}

/** The name the open dialog shows picked, then its 열기 (Enter). */
bool acceptDialog (const juce::String& title, juce::String& picked)
{
    int tries = 0;
    return withDialog (title, [&] (HWND dialog)
    {
        picked = fileNameIn (dialog);
        if (picked.isEmpty() && ++tries < 40) return false;
        return PostMessageW (dialog, WM_COMMAND, IDOK, 0) != FALSE;
    });
}

/** The menu [레코딩] drops (a modal window of its own) right after it showed: the n-th item picked as the keyboard does
    (down n times, Enter), or Esc for 0. True when a menu was there to take it. */
bool pickFromMenu (int n)
{
    auto* menu = juce::Component::getCurrentlyModalComponent();
    if (menu == nullptr)
        return false;
    if (n == 0)
        return menu->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
    for (int i = 0; i < n; ++i)
        menu->keyPressed (juce::KeyPress (juce::KeyPress::downKey));
    return menu->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));
}

juce::StringArray itemNames (const juce::PopupMenu& menu)
{
    juce::StringArray names;
    for (juce::PopupMenu::MenuItemIterator it (menu); it.next();)
        names.add (it.getItem().text);
    return names;
}

class StudioTimelineTests final : public juce::UnitTest
{
public:
    StudioTimelineTests() : UnitTest ("LiveMix Studio Timeline mouse and shortcuts", "LiveMix") {}
    void runTest() override
    {
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path);
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine engine ("Local\\LiveMix.Studio." + juce::Uuid().toString());
        MixDocument doc (engine);
        engine.prepare (rate, 64);
        doc.applyToEngine();
        doc.addChannel(); doc.addChannel();
        LiveMixLookAndFeel theme;
        livemix::MainComponent main (doc, settings);
        main.setLookAndFeel (&theme);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        beginTest ("the main recording menu drops 새로 만들기 and 불러오기 every time, the window open or not; cancelling leaves edits and disk alone");
        auto* recordingMenu = dynamic_cast<StudioMenuItem*> (main.findChildWithID ("menu-recording"));
        expect (recordingMenu && ! window.isVisible() && ! c.hasFile());
        if (! recordingMenu) return;
        expect (itemNames (StudioWindow::sessionMenu()) == juce::StringArray { tr ("새로 만들기"), tr ("불러오기") });
        const auto closed = [&] { return pumpUntil ([&] { return juce::Component::getCurrentlyModalComponent() == nullptr
                                                                && ! recordingMenu->isMenuOpen(); }); };
        recordingMenu->onClick();
        expect (recordingMenu->isMenuOpen() && pickFromMenu (0) && closed() && ! window.isVisible(),
                "Esc closes the menu, [레코딩] no longer lit");
        recordingMenu->onClick();
        expect (pickFromMenu (1) && cancelFolderChooser() && ! recordingMenu->isMenuOpen() && ! window.isVisible() && ! c.hasFile());
        const auto initial = temp.path.getChildFile ("Initial");
        expect (initial.createDirectory().wasOk() && c.useFolder (initial).wasOk());
        window.open (&main);
        expect (inputMethodOff (window), "the recording window opens with Windows' input method off: G / H / R work in Korean input");
        recordingMenu->onClick();   // open too: 새로 만들기 or 불러오기 (another session); cancelled, the open one stays
        expect (pickFromMenu (1) && cancelFolderChooser() && window.isVisible() && c.getFile().getParentDirectory() == initial);
        recordingMenu->onClick();
        expect (pickFromMenu (2) && cancelDialog (tr ("세션 열기")) && window.isVisible()
                && c.getFile().getParentDirectory() == initial);
        auto& content = *window.getContentComponent();
        const auto onDisk = c.getFile().loadFileAsString();
        c.setMute (c.getSession().tracks.front().id, true);
        expect (content.keyPressed (juce::KeyPress ('N', ctrl, 0)) && cancelFolderChooser());
        expect (c.isDirty() && c.getWorkingFolder() == initial && c.getFile().loadFileAsString() == onDisk);
        expect (c.open (c.getFile()).wasOk());
        // 불러오기 with the window closed: the open dialog where the last session is, the newest session there picked
        // (gom: "기존꺼 불러오려면 세션폴더를 또지정해야됨"); 열기 opens it and shows the window
        const auto copy = initial.getChildFile ("Copy.lmrec");
        expect (SessionFile::save (c.getSession(), copy).wasOk()
                && copy.setLastModificationTime (juce::Time::getCurrentTime() + juce::RelativeTime::seconds (10)));
        window.closeButtonPressed();
        expect (! window.isVisible());
        recordingMenu->onClick();
        juce::String picked;
        expect (pickFromMenu (2) && acceptDialog (tr ("세션 열기"), picked)
                && pumpUntil ([&] { return window.isVisible() && c.getFile() == copy; }), "불러오기 picked " + picked);
        expect (picked == "Copy" || picked == "Copy.lmrec", picked);   // the dialog may show it without its extension
        auto* timeline = dynamic_cast<StudioTimeline*> (content.findChildWithID ("studio-timeline"));
        auto* headers = dynamic_cast<StudioTrackHeaders*> (content.findChildWithID ("studio-headers"));

        beginTest ("click and Ctrl+E split only the pointed region; Delete, cut, copy and paste keep later clips in place");
        expect (timeline && headers && window.isVisible());
        if (! timeline || ! headers) return;
        const auto folder = temp.path.getChildFile ("Audio Files");
        expect (folder.createDirectory().wasOk());
        const auto mono = makeTake (folder, "Voice", 1), stereo = makeTake (folder, "Room", 2);
        auto session = c.getSession();
        session.rateEstablished = true;
        session.tracks[0].clips = { mono };
        session.tracks[0].clips[0].fadeIn = 4 * rate;
        session.tracks[0].clips[0].fadeOut = 3 * rate;
        auto later = mono; later.id = juce::Uuid(); later.position = 28 * rate; later.length = 3 * rate;
        session.tracks[0].clips.push_back (later);
        auto middle = mono; middle.id = juce::Uuid();
        session.tracks[1].clips = { middle };
        session.tracks[2].clips = { stereo };
        const auto file = temp.path.getChildFile ("Edit.lmrec");
        const auto reset = [&] { expect (SessionFile::save (session, file).wasOk() && c.open (file).wasOk()); };
        reset();
        const auto point = [&] (double seconds, int row, int y)
        {
            return Point (static_cast<float> ((seconds - timeline->getStart()) * timeline->getPixelsPerSecond()),
                          static_cast<float> (look::topHeight + row * Track::defaultHeight - timeline->getScrollY() + y));
        };
        const auto key = [&] (int code, int mods = ctrl) { expect (content.keyPressed (juce::KeyPress (code, mods, 0))); };
        const auto click = [&] (int seconds, int row = 0) { gesture (*timeline, point (seconds, row, 32)); };
        const auto range = [&] (int from, int to, int row = 0)
        {
            gesture (*timeline, point (from, row, 32), { point (to, row, 32) });
        };
        const auto& tracks = c.getSession().tracks;
        const auto spans = [&] (int row, std::initializer_list<std::pair<int, int>> positions)
        {
            const auto& clips = tracks[static_cast<size_t> (row)].clips;
            return std::equal (clips.begin(), clips.end(), positions.begin(), positions.end(), [] (const Clip& clip, auto span)
            {
                return clip.position == span.first * rate && clip.end() == span.second * rate;
            });
        };
        click (8); key ('e');
        expect (spans (0, { { 0, 8 }, { 8, 20 }, { 28, 31 } }) && tracks[0].clips.back().id == later.id);
        expect (spans (1, { { 0, 20 } }) && tracks[1].clips.front().id == middle.id
                && spans (2, { { 0, 20 } }) && tracks[2].clips.front().id == stereo.id);
        key ('z'); expect (! c.canUndo());
        key ('z', ctrl | shift); expect (tracks[0].clips.size() == 3);
        key ('z'); key ('y'); expect (tracks[0].clips.size() == 3); key ('z');
        range (5, 8); key (juce::KeyPress::deleteKey, 0);
        expect (spans (0, { { 0, 5 }, { 8, 20 }, { 28, 31 } }));
        key ('z'); range (5, 8); key ('x');
        expect (spans (0, { { 0, 5 }, { 8, 20 }, { 28, 31 } }));
        click (12); key ('v');
        expect (spans (0, { { 0, 5 }, { 8, 12 }, { 12, 15 }, { 15, 20 }, { 28, 31 } })
                && tracks[0].clips[2].sourceStart == 5 * rate && tracks[0].clips[3].sourceStart == 15 * rate);
        range (3, 6, 2); key ('c'); click (22); key ('v');
        expect (tracks[0].clips.size() == 6 && tracks[0].clips[4].file == stereo.file && tracks[0].clips[4].position == 22 * rate);
        const auto expected = temp.path.getChildFile ("Expected.lmrec");
        expect (SessionFile::save (c.getSession(), expected).wasOk());
        key ('s');
        expect (! c.isDirty() && file.hasIdenticalContentTo (expected));
        expect (c.open (file).wasOk() && spans (0, { { 0, 5 }, { 8, 12 }, { 12, 15 }, { 15, 20 }, { 22, 25 }, { 28, 31 } })
                && tracks[0].clips[4].file == stereo.file);

        beginTest ("Ctrl-click track names, cut and paste to non-adjacent tracks without touching the middle track");
        reset();
        range (4, 9);
        gesture (*headers, { 60, static_cast<float> (look::topHeight + 2 * Track::defaultHeight + 12) }, {}, ctrl);
        expect (c.getSelection().tracks == std::vector<juce::Uuid> { tracks[0].id, tracks[2].id });
        key ('x');
        expect (spans (0, { { 0, 4 }, { 9, 20 }, { 28, 31 } }) && spans (2, { { 0, 4 }, { 9, 20 } }));
        key ('v');
        expect (spans (0, { { 0, 4 }, { 4, 9 }, { 9, 20 }, { 28, 31 } }) && tracks[0].clips[1].file == mono.file);
        expect (spans (1, { { 0, 20 } }) && tracks[1].clips.front().id == middle.id);
        expect (spans (2, { { 0, 4 }, { 4, 9 }, { 9, 20 } }) && tracks[2].clips[1].file == stereo.file);

        beginTest ("grab, trim and fade drags undo in one step; repeats and returning to mouse-down preserve the original");
        reset();
        const auto first = [&]() -> const Clip& { return tracks.front().clips.front(); };
        const auto leftFade = point (0, 0, 8).translated (3, 0), rightFade = point (20, 0, 8).translated (-3, 0);
        const auto leftEdge = point (0, 0, 35).translated (3, 0), rightEdge = point (20, 0, 35).translated (-3, 0);
        const auto grab = point (8, 0, 68);
        for (const auto down : { leftFade, rightFade, leftEdge, rightEdge, grab })
        {
            gesture (*timeline, down, { down, down.translated (0, 2) });
            expect (! c.canUndo() && ! c.isDirty());
            gesture (*timeline, down, { down.translated (20, 0), down });
            expect (! c.canUndo() && ! c.isDirty());
        }
        const auto drag = [&] (Point down, Point to)
        {
            gesture (*timeline, down, { (down + to) * 0.5f, to });
            expect (c.canUndo() && c.isDirty() && tracks[0].clips.back().id == later.id && tracks[0].clips.back().position == 28 * rate);
        };
        const auto undo = [&] { key ('z'); expect (! c.canUndo() && ! c.isDirty()); };
        drag (grab, point (11, 0, 68)); expect (first().position == 3 * rate); undo();
        drag (leftEdge, point (2, 0, 35).translated (3, 0)); expect (first().sourceStart == 2 * rate); undo();
        drag (rightEdge, point (17, 0, 35).translated (-3, 0)); expect (first().end() == 17 * rate); undo();
        drag (leftFade, point (6, 0, 8)); expect (first().fadeIn == 6 * rate && first().fadeOut == 3 * rate); undo();
        drag (rightFade, point (15, 0, 8)); expect (first().fadeIn == 4 * rate && first().fadeOut == 5 * rate); undo();

        beginTest ("Ctrl+S and reopening preserve the source, position, edges and fades of a dragged split region");
        click (8); key ('e');
        gesture (*timeline, point (14, 0, 68), { point (17, 0, 68) });
        gesture (*timeline, point (11, 0, 35).translated (3, 0), { point (12, 0, 35).translated (3, 0) });
        gesture (*timeline, point (23, 0, 35).translated (-3, 0), { point (22, 0, 35).translated (-3, 0) });
        gesture (*timeline, point (12, 0, 8).translated (3, 0), { point (14, 0, 8) });
        gesture (*timeline, point (22, 0, 8).translated (-3, 0), { point (18, 0, 8) });
        key ('s');
        window.discardChanges();
        expect (! window.isVisible() && ! c.hasFile());
        expect (c.open (file).wasOk() && spans (0, { { 0, 8 }, { 12, 22 }, { 28, 31 } }));
        window.open (&main);
        if (tracks.front().clips.size() == 3)
        {
            const auto& region = tracks.front().clips[1];
            expect (region.file == mono.file && region.sourceStart == 9 * rate
                    && region.fadeIn == 2 * rate && region.fadeOut == 4 * rate);
        }

        beginTest ("a duplicate's header, range and height handle target its own row");
        reset();
        const auto dub = c.duplicateTrack (tracks.front().id);
        expect (! dub.isNull() && tracks.size() == 4 && tracks[1].id == dub);
        if (dub.isNull()) return;
        const float dubTop = static_cast<float> (timeline->laneTop (1));
        gesture (*headers, { 60, dubTop + 12 });
        expect (c.getSelection().tracks == std::vector<juce::Uuid> { dub });
        gesture (*headers, { 38, dubTop + 32 });
        expect (tracks[1].recArm && ! tracks[0].recArm);
        range (3, 8, 1);
        expect (c.getSelection().isRange() && c.getSelection().tracks == std::vector<juce::Uuid> { dub });
        const Point edge { 100, static_cast<float> (timeline->laneTop (2) - 1) };
        gesture (*headers, edge, { edge.translated (0, 20) });
        expect (tracks[1].height == Track::defaultHeight + 20 && tracks[0].height == Track::defaultHeight);
        expect (timeline->getHeightHandle() == 1 && c.deleteTrack (dub) && timeline->getHeightHandle() == -1);

        beginTest ("a device input header arms its own track and leaves the mixer's input switch alone");
        engine.prepare (rate, 64, juce::BigInteger (1));
        const auto direct = c.addInputTrack (0, false);
        expect (tracks.size() == 4 && tracks.back().id == direct);
        if (direct.isNull()) return;
        const auto directTop = static_cast<float> (timeline->laneTop (3));
        const bool mixerOn = c.isChannelOn (tracks.front().id);
        gesture (*headers, { 38, directTop + 32 });
        gesture (*headers, { 69, directTop + 32 });
        expect (tracks.back().recArm && ! tracks.front().recArm && ! c.isChannelOn (direct) && c.isChannelOn (tracks.front().id) == mixerOn);

        beginTest ("mixed lane heights share ruler, hit, selection, header and scroll boundaries");
        reset();
        c.setTrackHeight (tracks[0].id, 56);
        c.setTrackHeight (tracks[1].id, 367);
        c.setTrackHeight (tracks[2].id, 189);
        timeline->setSize (timeline->getWidth(), 230);
        timeline->setScrollY (42);
        const int secondTop = look::topHeight + 56 - 42, thirdTop = secondTop + 367;
        expectEquals (timeline->contentHeight(), 56 + 367 + 189);
        expectEquals (timeline->laneTop (1), secondTop);
        expectEquals (timeline->laneTop (2), thirdTop);
        expectEquals (timeline->rowAt (look::topHeight - 1), -1);
        expectEquals (timeline->rowAt (secondTop - 1), 0);
        expectEquals (timeline->rowAt (secondTop), 1);
        expectEquals (timeline->rowAt (thirdTop + 188), 2);
        expectEquals (timeline->rowAt (thirdTop + 189), -1);
        gesture (*headers, { 60, static_cast<float> (secondTop + 12) });
        expect (c.getSelection().tracks == std::vector<juce::Uuid> { tracks[1].id });
        const auto upper = Point (65, static_cast<float> (secondTop + 2 + (367 - 6) / 2 - 1));
        gesture (*timeline, upper, { upper.translated (20, 0) });
        expect (c.getSelection().isRange() && ! c.canUndo());
        const auto lower = upper.translated (0, 1);
        gesture (*timeline, lower, { lower.translated (20, 0) });
        expect (c.canUndo() && tracks[1].clips.front().position == 2 * rate);
        content.resized();
        timeline->setScrollY (0);

        beginTest ("a lane's bottom edge drags its height in the lanes and the headers, lit in both");
        reset();
        content.resized();
        timeline->setScrollY (0);
        const auto edgeOf = [&] (int row) { return static_cast<float> (timeline->laneTop (row + 1) - 1); };
        const int bottom0 = look::topHeight + Track::defaultHeight;
        expectEquals (timeline->heightRowAt (bottom0 - 5), -1);   // the region's last row
        expectEquals (timeline->heightRowAt (bottom0 - 4), 0);
        expectEquals (timeline->heightRowAt (bottom0 + 1), 0);
        expectEquals (timeline->heightRowAt (bottom0 + 2), -1);   // the next region's first row
        expectEquals (timeline->heightRowAt (bottom0 + Track::defaultHeight), 1);
        const auto at = [] (juce::Component& target, float x, float y) { return mouse (target, { x, y }, { x, y }, 0, false); };
        timeline->mouseMove (at (*timeline, 700, edgeOf (0)));
        expectEquals (timeline->getHeightHandle(), 0);
        timeline->mouseMove (at (*timeline, 700, edgeOf (0) - 20));
        expectEquals (timeline->getHeightHandle(), -1);
        headers->mouseMove (at (*headers, 100, edgeOf (1)));
        expectEquals (timeline->getHeightHandle(), 1);
        headers->mouseExit (at (*headers, 100, edgeOf (1)));
        expectEquals (timeline->getHeightHandle(), -1);

        gesture (*timeline, { 700, edgeOf (0) }, { { 700, edgeOf (0) + 20 }, { 700, edgeOf (0) + 40 } });
        expectEquals (tracks[0].height, Track::defaultHeight + 40);
        expect (! c.canUndo() && c.isDirty() && tracks[0].clips.size() == 2);   // not an edit; saved with the session
        expectEquals (timeline->laneTop (1), look::topHeight + Track::defaultHeight + 40);
        gesture (*headers, { 100, edgeOf (1) }, { { 100, edgeOf (1) - 300 } });
        expectEquals (tracks[1].height, Track::minHeight);
        gesture (*headers, { 100, edgeOf (1) }, { { 100, edgeOf (1) + 2000 } });
        expectEquals (tracks[1].height, Track::maxHeight);
        expectEquals (timeline->laneTop (2) - timeline->laneTop (1), Track::maxHeight);
        key ('s');
        expect (! c.isDirty() && c.open (file).wasOk());
        expect (tracks[0].height == Track::defaultHeight + 40 && tracks[1].height == Track::maxHeight);

        beginTest ("트랙 크기 + / − make every region a step taller / shorter from its own height; the time zoom stays");
        reset();   // gom 2026-12-10: "트랙크기가 확대 축소가아니라 리전 크기를 조절하는걸 말한거야"
        content.resized();
        timeline->setScrollY (0);
        {
            auto* taller = dynamic_cast<juce::Button*> (findDeep (content, "studio-track-size-plus"));
            auto* shorter = dynamic_cast<juce::Button*> (findDeep (content, "studio-track-size-minus"));
            expect (taller != nullptr && shorter != nullptr);
            if (taller != nullptr && shorter != nullptr)
            {
                c.setTrackHeight (tracks[1].id, 200);   // one dragged taller before
                expect (c.save().wasOk() && ! c.isDirty());
                const auto pps = timeline->getPixelsPerSecond();
                const bool couldUndo = c.canUndo();
                const auto heights = [&]
                {
                    std::vector<int> h;
                    for (const auto& t : tracks)
                        h.push_back (t.height);
                    return h;
                };
                taller->onClick();
                expect (heights() == std::vector<int> { 138, 300, 138 }, "each region 1.5 times its own height");
                expect (c.isDirty() && c.canUndo() == couldUndo, "saved with the session, not an edit");
                expectEquals (timeline->laneTop (1), look::topHeight + 138);
                shorter->onClick();
                expect (heights() == std::vector<int> { Track::defaultHeight, 200, Track::defaultHeight });
                for (int i = 0; i < 12; ++i)
                    taller->onClick();
                expect (heights() == std::vector<int> (3, Track::maxHeight));
                expectEquals (timeline->laneTop (1), look::topHeight + Track::maxHeight);
                for (int i = 0; i < 12; ++i)
                    shorter->onClick();
                expect (heights() == std::vector<int> (3, Track::minHeight));
                expectWithinAbsoluteError (timeline->getPixelsPerSecond(), pps, 1.0e-9);   // G / H's, untouched
            }
        }

        beginTest ("파형 크기 sits right after 트랙 크기, then 녹음 모니터 showing 기본; its menu lists 기본, then this device's output pairs; off during a take");
        {   // gom 2026-12-10: "녹음 모니터 칸을 위에 하나 더 만들어 별도로 만지지 않으면 "기본"으로 해놓고", placed as "b안";
            // then "트랙크기 옆에 파형크기도 따로 넣고 녹음 모니터에서 asio 장치를 바꾸라는게 아니라 같은 asio 장치 내에서
            // 아웃풋을 다른걸 고르게 하라고"
            auto* monitor = dynamic_cast<PtMenuButton*> (findDeep (content, "studio-playback-monitor"));
            auto* taller = findDeep (content, "studio-track-size-plus");
            auto* shorter = findDeep (content, "studio-track-size-minus");
            auto* wavesUp = findDeep (content, "studio-wave-size-plus");
            auto* wavesDown = findDeep (content, "studio-wave-size-minus");
            auto* toolbar = findOfType<StudioToolbar> (content);
            expect (monitor != nullptr && taller != nullptr && shorter != nullptr && wavesUp != nullptr && wavesDown != nullptr
                    && toolbar != nullptr);
            if (monitor != nullptr && taller != nullptr && shorter != nullptr && wavesUp != nullptr && wavesDown != nullptr
                && toolbar != nullptr)
            {
                // 파형 크기 [+ | −]: the same buttons as 트랙 크기's, on their row, right after them; 녹음 모니터 after both
                expect (wavesUp->getX() > juce::jmax (taller->getRight(), shorter->getRight())
                        && wavesUp->getX() - shorter->getRight() < 40 && wavesDown->getX() > wavesUp->getRight()
                        && wavesUp->getY() == taller->getY() && wavesUp->getHeight() == taller->getHeight()
                        && wavesUp->getWidth() == taller->getWidth() && wavesDown->getWidth() == shorter->getWidth()
                        && wavesUp->isVisible() && wavesDown->isVisible(),
                        wavesUp->getBounds().toString() + " / " + shorter->getBounds().toString());
                expect (monitor->getX() > juce::jmax (wavesUp->getRight(), wavesDown->getRight()) && monitor->isVisible());

                const auto shown = [&] { return monitor->getValue() + (monitor->isWarning() ? " !" : ""); };
                expect (monitor->getTitle() == tr ("녹음 모니터") && monitor->isEnabled());
                expect (c.getPlaybackOutput() == -1 && shown() == tr ("기본") && monitor->getTooltip().isEmpty(), shown());

                // a pair this device does not have (no audio device runs here): the pair, warned, and why
                window.pickPlaybackMonitor (2);
                expect (c.getPlaybackOutput() == 2 && settings.getStudioPlaybackOutput() == 2);
                expect (shown() == "3-4 !" && monitor->getTooltip() == trf ("지금 장치에 {0}-{1} 출력이 없어 기본으로 재생합니다.", 3, 4),
                        shown() + " / " + monitor->getTooltip());
                window.pickPlaybackMonitor (-1);
                expect (c.getPlaybackOutput() == -1 && settings.getStudioPlaybackOutput() == -1
                        && shown() == tr ("기본") && monitor->getTooltip().isEmpty(), shown());

                // remembered on this PC: the window opened again shows it
                settings.setStudioPlaybackOutput (4);
                c.windowClosed();
                c.windowOpened();
                c.setCollabSource (c.getCollabSource());   // anything: the window reads the state again
                expect (shown() == "5-6 !", shown());
                window.pickPlaybackMonitor (-1);

                toolbar->setTransport (false, true);
                expect (! monitor->isEnabled(), "the pair does not change under a take");
                toolbar->setTransport (false, false);
                expect (monitor->isEnabled());

                // the menu: 기본, then the device's output pairs written as the main window's pickers write them
                const juce::StringArray six { "Out 1", "Out 2", "Out 3", "Out 4", "Out 5", "Out 6" };
                auto menu = StudioWindow::playbackMonitorMenu (-1, six);
                expect (menuItems (menu) == juce::StringArray { "* " + tr ("기본"), "1-2  Out 1", "3-4  Out 3", "5-6  Out 5" },
                        menuItems (menu).joinIntoString (" | "));
                menu = StudioWindow::playbackMonitorMenu (2, six);
                expect (menuItems (menu) == juce::StringArray { tr ("기본"), "1-2  Out 1", "* 3-4  Out 3", "5-6  Out 5" },
                        menuItems (menu).joinIntoString (" | "));
                std::vector<int> ids;
                for (juce::PopupMenu::MenuItemIterator it (menu); it.next();)
                    if (! it.getItem().isSeparator)
                        ids.push_back (it.getItem().itemID);
                expect (ids == std::vector<int> { 1, 2, 4, 6 }, "1 = 기본, else the pair's first output + 2");
                // picked on a device with more outputs: kept, ticked and greyed
                menu = StudioWindow::playbackMonitorMenu (6, six);
                expect (menuItems (menu) == juce::StringArray { tr ("기본"), "1-2  Out 1", "3-4  Out 3", "5-6  Out 5", "* 7-8 (off)" },
                        menuItems (menu).joinIntoString (" | "));
                // an odd output count lists whole pairs only; no device lists 기본 alone
                menu = StudioWindow::playbackMonitorMenu (-1, { "L", "R", "Mono" });
                expect (menuItems (menu) == juce::StringArray { "* " + tr ("기본"), "1-2  L" }, menuItems (menu).joinIntoString (" | "));
                menu = StudioWindow::playbackMonitorMenu (-1, {});
                expect (menuItems (menu) == juce::StringArray { "* " + tr ("기본") });
                expect (StudioWindow::playbackMonitorText (-1, six) == tr ("기본")
                        && StudioWindow::playbackMonitorText (2, six) == "3-4  Out 3"
                        && StudioWindow::playbackMonitorText (2, {}) == "3-4");
            }
        }

        beginTest ("G / H zoom along the time; 파형 크기, the bottom bar's buttons and Ctrl+Alt+[ / ] size the waveforms 1..32 times");
        reset();
        const auto pps = timeline->getPixelsPerSecond();
        key ('H', 0);
        expectWithinAbsoluteError (timeline->getPixelsPerSecond(), pps * 2.0, 1.0e-9);
        key ('G', 0);
        key ('G', 0);
        expectWithinAbsoluteError (timeline->getPixelsPerSecond(), pps * 0.5, 1.0e-9);
        key ('H', 0);
        auto* smaller = dynamic_cast<juce::Button*> (findDeep (content, "studio-wave-smaller"));
        auto* bigger = dynamic_cast<juce::Button*> (findDeep (content, "studio-wave-bigger"));
        expect (smaller && bigger && timeline->getWaveScale() == 1);
        if (smaller && bigger)
        {
            expect (! smaller->isEnabled() && bigger->isEnabled());
            expect (smaller->getTitle() == tr ("파형 작게") && bigger->getTitle() == tr ("파형 크게"));
            bigger->onClick();
            expectEquals (timeline->getWaveScale(), 2);
            expect (smaller->isEnabled());
            key (']', ctrl | juce::ModifierKeys::altModifier);
            expectEquals (timeline->getWaveScale(), 4);
            key ('[', ctrl | juce::ModifierKeys::altModifier);
            expectEquals (timeline->getWaveScale(), 2);
            for (int i = 0; i < 6; ++i)
                bigger->onClick();
            expect (timeline->getWaveScale() == StudioTimeline::maxWaveScale && ! bigger->isEnabled());
            for (int i = 0; i < 6; ++i)
                key ('[', ctrl | juce::ModifierKeys::altModifier);
            expect (timeline->getWaveScale() == 1 && ! smaller->isEnabled() && bigger->isEnabled());
            expect (! c.isDirty() && ! c.canUndo());   // the view only

            // the top bar's 파형 크기 + / − (gom 2026-12-10 "트랙크기 옆에 파형크기도 따로 넣고"): the same waveforms, the
            // same steps, and both bars dim what can go no further whichever was pressed
            auto* topBigger = dynamic_cast<juce::Button*> (findDeep (content, "studio-wave-size-plus"));
            auto* topSmaller = dynamic_cast<juce::Button*> (findDeep (content, "studio-wave-size-minus"));
            expect (topBigger && topSmaller);
            if (topBigger && topSmaller)
            {
                expect (topBigger->isEnabled() && ! topSmaller->isEnabled());
                expect (topBigger->getTitle() == tr ("파형 크게") && topSmaller->getTitle() == tr ("파형 작게"));
                const auto firstHeight = c.getSession().tracks.empty() ? 0 : c.getSession().tracks[0].height;
                topBigger->onClick();
                expectEquals (timeline->getWaveScale(), 2);
                expect (topSmaller->isEnabled() && smaller->isEnabled());
                expect (c.getSession().tracks.empty() || c.getSession().tracks[0].height == firstHeight, "트랙 크기 untouched");
                bigger->onClick();
                key (']', ctrl | juce::ModifierKeys::altModifier);
                expectEquals (timeline->getWaveScale(), 8);
                for (int i = 0; i < 3; ++i)
                    topBigger->onClick();
                expect (timeline->getWaveScale() == StudioTimeline::maxWaveScale && ! topBigger->isEnabled() && ! bigger->isEnabled());
                for (int i = 0; i < 5; ++i)
                    topSmaller->onClick();
                expect (timeline->getWaveScale() == 1 && ! topSmaller->isEnabled() && ! smaller->isEnabled()
                        && topBigger->isEnabled() && bigger->isEnabled());
                expect (! c.isDirty() && ! c.canUndo());
            }
        }

        beginTest ("H zooms in down to single samples (8 px a sample at 48 kHz) and draws the samples themselves, L over R");
        reset();
        content.resized();
        timeline->setScrollY (0);
        const auto usual = timeline->getPixelsPerSecond();
        for (int i = 0; i < 40; ++i)
            key ('H', 0);
        expectWithinAbsoluteError (timeline->getPixelsPerSecond(), 384000.0, 1.0e-6);
        timeline->setStart (5.0);   // inside the takes on rows 1 and 2, clear of fades
        {
            const auto shot = timeline->createComponentSnapshot (timeline->getLocalBounds());
            // how much of a 1 px line lies on the rows around where StudioTimeline puts a band's value (a constant take: the
            // 256-frame peaks would draw no line at all), off the region's grid lines
            int x = timeline->getWidth() / 2;
            while (x % 192 <= 2 || x % 192 >= 190)
                ++x;
            const auto line = [&] (int bandTop, int bandHeight, float value)
            {
                const float mid = (float) bandTop + (float) bandHeight * 0.5f, half = (float) bandHeight * 0.5f * 0.94f;
                const int y = (int) std::floor (mid - value * half);
                const float fill = look::region.fill.getBlue(), wave = look::region.wave.getBlue();
                float sum = 0;
                for (int dy = -2; dy <= 2; ++dy)
                    sum += juce::jlimit (0.0f, 1.0f, ((float) shot.getPixelAt (x, y + dy).getBlue() - fill) / (wave - fill));
                return sum;
            };
            const int body1 = timeline->laneTop (1) + 2 + 1 + 16, body2 = timeline->laneTop (2) + 2 + 1 + 16;   // clipTop, ring, name
            const int bodyHeight = Track::defaultHeight - 6 - 2 - 16;
            const auto single = line (body1, bodyHeight, 0.25f);
            const auto left = line (body2, bodyHeight / 2, 0.25f), right = line (body2 + bodyHeight / 2, bodyHeight - bodyHeight / 2, -0.5f);
            expect (single > 0.7f && single < 1.6f, "a mono take's samples: a line at 0.25 (" + juce::String (single) + ")");
            expect (left > 0.7f && left < 1.6f && right > 0.7f && right < 1.6f,
                    "a stereo take: L at 0.25 over R at -0.5 (" + juce::String (left) + ", " + juce::String (right) + ")");
        }
        key ('G', 0);
        expectWithinAbsoluteError (timeline->getPixelsPerSecond(), 192000.0, 1.0e-6);
        timeline->zoom (usual / timeline->getPixelsPerSecond());
        expect (std::abs (timeline->getPixelsPerSecond() - usual) < 1.0e-9 && ! c.isDirty() && ! c.canUndo());

        beginTest ("a held value keeps a 1 px line at every zoom; a one-sample click stays one pixel wide below 256 frames a pixel");
        {
            reset();
            content.resized();
            timeline->setScrollY (0);
            const auto before = timeline->getPixelsPerSecond();
            const float fill = look::region.fill.getBlue(), wave = look::region.wave.getBlue();
            const auto strength = [&] (const juce::Image& shot, int x, int y)
            {
                return juce::jlimit (0.0f, 1.0f, ((float) shot.getPixelAt (x, y).getBlue() - fill) / (wave - fill));
            };
            const auto rowOf = [] (int bandTop, int bandHeight, float value)
            {
                const float mid = (float) bandTop + (float) bandHeight * 0.5f, half = (float) bandHeight * 0.5f * 0.94f;
                return (int) std::floor (mid - value * half);
            };
            const int body1 = timeline->laneTop (1) + 2 + 1 + 16, body2 = timeline->laneTop (2) + 2 + 1 + 16;   // clipTop, ring, name
            const int bodyHeight = Track::defaultHeight - 6 - 2 - 16;

            // the constant takes (0.25; L 0.25 over R -0.5) from the peaks, then from the samples on both sides of 256
            // frames a pixel: before, a value held over a column drew nothing but the faint middle line
            for (const double speed : { 10.0, 150.0, 640.0, 4800.0 })
            {
                timeline->zoom (speed / timeline->getPixelsPerSecond());
                timeline->setStart (2.0);
                float single = 0, left = 0, right = 0;
                const auto drawn = [&]
                {
                    const auto shot = timeline->createComponentSnapshot (timeline->getLocalBounds());
                    // inside the takes (0 .. 20 s), off the regions' grid lines
                    int x = juce::jmin (timeline->getWidth() / 3, (int) (9.0 * speed));
                    while (x < timeline->getWidth() - 1 && strength (shot, x, rowOf (body1, bodyHeight, -0.8f)) > 0.05f)
                        ++x;
                    const auto line = [&] (int top, int height, float value)
                    {
                        float sum = 0;
                        for (int dy = -2; dy <= 2; ++dy)
                            sum += strength (shot, x, rowOf (top, height, value) + dy);
                        return sum;
                    };
                    single = line (body1, bodyHeight, 0.25f);
                    left = line (body2, bodyHeight / 2, 0.25f);
                    right = line (body2 + bodyHeight / 2, bodyHeight - bodyHeight / 2, -0.5f);
                    const auto fine = [] (float v) { return v > 0.7f && v < 1.6f; };
                    return fine (single) && fine (left) && fine (right);
                };
                expect (pumpUntil (drawn), juce::String (speed) + " px/s: lines at 0.25, L 0.25, R -0.5 (" + juce::String (single)
                                           + ", " + juce::String (left) + ", " + juce::String (right) + ")");
            }

            // a click one sample long at 75 frames a pixel: one column, not the 4 or 5 its 256-frame peak spanned
            const auto clickFile = folder.getChildFile ("Click.wav");
            {
                std::vector<float> silence ((size_t) (2 * rate), 0.0f);
                silence[(size_t) (rate + 1000)] = 0.9f;
                audio::WaveWriter writer;
                expect (writer.open (clickFile, rate, 1) && writer.write (silence.data(), silence.data(), 2 * rate)
                        && writer.close());
            }
            Clip clickClip;
            clickClip.name = "Click";
            clickClip.file = clickFile;
            clickClip.fileChannels = 1;
            clickClip.fileLength = clickClip.length = 2 * rate;
            auto clicked = session;
            clicked.tracks[1].clips = { clickClip };
            const auto clickSession = temp.path.getChildFile ("Click.lmrec");
            expect (SessionFile::save (clicked, clickSession).wasOk() && c.open (clickSession).wasOk());
            timeline->zoom (640.0 / timeline->getPixelsPerSecond());
            timeline->setStart (0.9);
            {
                const auto shot = timeline->createComponentSnapshot (timeline->getLocalBounds());
                const int clickX = (int) std::floor (((double) (rate + 1000) / rate - 0.9) * 640.0);
                int wide = 0;
                for (int x = clickX - 8; x <= clickX + 8; ++x)
                    if (strength (shot, x, rowOf (body1, bodyHeight, 0.6f)) > 0.5f
                        && strength (shot, x, rowOf (body1, bodyHeight, -0.8f)) < 0.2f)
                        ++wide;
                expect (wide == 1, "a one-sample click at 75 frames a pixel: " + juce::String (wide) + " columns");
            }
            reset();
            timeline->zoom (before / timeline->getPixelsPerSecond());
        }

        beginTest ("the narrowest 레코딩 window keeps why a take did not start whole in the status line");
        {
            auto* message = dynamic_cast<text::TwoLineMessage*> (findDeep (content, "studio-message"));
            auto* monitor = dynamic_cast<PtMenuButton*> (findDeep (content, "studio-playback-monitor"));
            const int narrowest = window.getConstrainer() != nullptr ? window.getConstrainer()->getMinimumWidth() : 0;
            expect (message != nullptr && monitor != nullptr && narrowest >= 820);
            if (message != nullptr && monitor != nullptr && narrowest > 0)
            {
                const auto size = window.getBounds();
                const auto before = monitor->getValue();
                const bool beforeWarning = monitor->isWarning();
                window.setSize (1200, size.getHeight());   // the first window: every cell at its width
                expect (monitor->getWidth() == 132, "녹음 모니터 in the first window: " + juce::String (monitor->getWidth()) + " px");
                monitor->setValue (ko ("3-4  OUT 2"), false);
                expect (monitor->getShownValue() == ko ("3-4  OUT 2") && monitor->showsCaret(), monitor->getShownValue());
                monitor->setValue (before, beforeWarning);
                window.setSize (narrowest, size.getHeight());
                // a narrower bar takes 녹음 모니터's room first, 기본 still whole beside the caret (review 2026-12-10:
                // the window fitted to a 1366 x 768 screen at 125 % had no status line left)
                expect (monitor->getRight() < message->getX(), "녹음 모니터 whole, before the status line");
                expect (narrowest <= 1093, "a 1366 x 768 screen at 125 %: " + juce::String (narrowest) + " px");
                expect (monitor->getWidth() <= 132 && message->getWidth() >= 170
                            && ! text::middleText (PtTextButton::font(), tr ("기본"), monitor->getWidth() - 36).containsChar (0x2026),
                        juce::String (monitor->getWidth()) + " / " + juce::String (message->getWidth()));
                // ...and a pair reads whole there too: its channel name gives way first, then the caret - with the warning
                // triangle as well (review 2026-12-10: '3-4  OUT 2' read '… 2', and the triangle left 9 px of '3-4')
                for (const auto& [chosen, pair, warn] : { std::tuple { ko ("3-4  OUT 2"), "3-4", false },
                                                         std::tuple { ko ("11-12  Line Out 11"), "11-12", false },
                                                         std::tuple { ko ("3-4"), "3-4", true },
                                                         std::tuple { ko ("5-6  Out 5"), "5-6", true } })
                {
                    monitor->setValue (chosen, warn);
                    const auto read = monitor->getShownValue();
                    expect (read == pair || (read.startsWith (juce::String (pair) + "  ") && read.endsWith (ko ("…"))),
                            chosen + (warn ? " !" : "") + " at " + juce::String (monitor->getWidth()) + " px: '" + read + "'");
                }
                monitor->setValue (ko ("3-4  OUT 2"), false);
                expect (monitor->showsCaret(), "the caret stays while the pair fits beside it");
                monitor->setValue (before, beforeWarning);
                const auto noArm = tr ("녹음 대기 중인 마이크 트랙이 없습니다.");
                const auto otherRate = trf ("장치 레이트({0} Hz)가 세션 레이트({1} Hz)와 다릅니다.", "192000", "44100");
                const auto shown = [&] (const juce::String& text, int width) { return text::twoLines (message->getFont(), text, width); };
                const auto needs = [&] (const juce::String& text)
                {
                    int width = 400;
                    while (width > 1 && ! shown (text, width - 1).containsChar (0x2026))
                        --width;
                    return width;
                };
                logMessage ("narrowest window " + juce::String (narrowest) + " px: 녹음 모니터 " + juce::String (monitor->getWidth())
                            + " px, status line " + juce::String (message->getWidth())
                            + " px, needs " + juce::String (needs (noArm)) + " / " + juce::String (needs (otherRate)));
                key ('R', 0);   // nothing armed
                expect (message->getText() == noArm && ! message->getShownText().containsChar (0x2026), message->getShownText());
                expect (! shown (otherRate, message->getWidth()).containsChar (0x2026), shown (otherRate, message->getWidth()));
                message->setText ({}, juce::dontSendNotification);
                window.setBounds (size);
            }
        }

        beginTest ("the button under play sets where the playhead goes when playback stops, lit by default");
        auto* back = dynamic_cast<juce::Button*> (findDeep (content, "studio-return-to-start"));
        expect (back && back->getToggleState() && c.getReturnToStart());
        if (back)
        {
            expect (back->getTitle() == tr ("멈추면 처음 시점으로") && back->getTooltip() == back->getTitle());
            expect (back->getBounds().getY() > findDeep (content, "studio-play")->getBounds().getBottom());
            back->setToggleState (false, juce::sendNotification);   // as its click: the state, then onClick
            expect (! c.getReturnToStart() && ! settings.getStudioReturnToStart() && ! back->getToggleState());
            back->setToggleState (true, juce::sendNotification);
            expect (c.getReturnToStart() && settings.getStudioReturnToStart());
            c.setReturnToStart (false);
            expect (! back->getToggleState());
            c.setReturnToStart (true);
            expect (back->getToggleState());
        }

        beginTest ("closed windows ignore the retired global id; the local recording key only starts a take");
        reset();
        const auto removed = tracks.front().channelId;
        const auto disk = file.loadFileAsString();
        window.closeButtonPressed();
        doc.removeChannel (removed);
        const auto added = doc.addChannel();
        expect (! window.isVisible() && ! c.isDirty() && c.getSession().findTrack (added) == nullptr);
        bool secured = false;
        window.secureSession ([&] (bool ok) { secured = ok; });
        expect (secured && file.loadFileAsString() == disk);
        window.open (&main);
        const auto* retained = c.getSession().findTrack (removed);
        expect (retained && ! retained->hasChannel && retained->clips.size() == 2 && c.getSession().findTrack (added));
        const auto live = doc.addChannel();
        expect (c.getSession().findTrack (live) != nullptr);
        window.closeButtonPressed();
        const auto hot = doc.addChannel();
        expect (! c.isDirty() && c.getSession().findTrack (hot) == nullptr);
        main.hotkeyPressed (37);
        expect (! window.isVisible() && ! c.isRecording());
        window.open (&main);
        c.setRecArm (hot, true);   // every ● starts off (gom 2026-12-10)
        expect (content.findChildWithID ("studio-menu-import") != nullptr);
        expect (! content.keyPressed (juce::KeyPress ('r', ctrl, 0)) && ! c.isRecording());
        juce::TextEditor editor;
        content.addAndMakeVisible (editor);
        editor.grabKeyboardFocus();
        const auto rKey = juce::KeyPress ('R', 0, 'r');
        expect (! content.keyPressed (rKey) && editor.keyPressed (rKey) && editor.getText() == "r" && ! c.isRecording());
        content.grabKeyboardFocus();
        settings.setStudioRecordHotkey ({});
        expect (! content.keyPressed (rKey) && ! c.isRecording());
        settings.setStudioRecordHotkey ("ctrl + alt + F9");
        expect (! content.keyPressed (juce::KeyPress (juce::KeyPress::F9Key)) && ! c.isRecording());
        key (juce::KeyPress::F9Key, ctrl | juce::ModifierKeys::altModifier);
        expect (c.isRecording());
        c.stop();
        settings.setStudioRecordHotkey ("R");
        key ('r', 0);
        key ('r', 0);
        expect (window.isVisible() && c.isRecording() && c.getSession().findTrack (hot));
        if (auto* menu = dynamic_cast<StudioMenuItem*> (main.findChildWithID ("menu-recording")))
            menu->onClick();   // a take running: the window only comes up, nothing asked over the take
        expect (window.isVisible() && c.isRecording() && juce::Component::getCurrentlyModalComponent() == nullptr);
        juce::AudioBuffer<float> out (2, 64);
        engine.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64);
        window.closeButtonPressed();
        const auto* punched = c.getSession().findTrack (hot);
        expect (! c.isRecording() && ! window.isVisible() && punched && punched->clips.size() == 1 && punched->clips.front().length == 64);
    }
};
static StudioTimelineTests studioTimelineTests;

// The status line's and the export window's long text (StudioText.h): a path in any language gets the second line,
// and a long last name keeps its end - where two takes or folders usually differ.
class StudioTextTests final : public juce::UnitTest
{
public:
    StudioTextTests() : UnitTest ("LiveMix Studio long text", "LiveMix") {}
    void runTest() override
    {
        namespace text = livemix::studio::text;
        const auto font = look::words (11.0f, false);
        const auto widthOf = [&] (const juce::String& s) { return juce::GlyphArrangement::getStringWidthInt (font, s); };
        const auto dots = ko ("…");
        constexpr int rounding = 2;   // the parts are measured apart, the result as one string

        beginTest ("a path right after a Japanese full stop takes the second line and keeps its file name's end");
        const auto reason = ko ("レコーディングセッションを保存できません。");
        const auto deep = ko ("C:\\Users\\claude\\Documents\\LiveMix 녹음\\디자인 확인\\디자인 확인용 아주 긴 이름의 레코딩 세션.lmrec");
        expectEquals (text::pathStart (reason + deep), reason.length());
        expectEquals (text::pathStart ("ABC:\\x"), -1);
        const auto shown = text::twoLines (font, reason + deep, widthOf (reason) + 40);
        expectEquals (shown.upToFirstOccurrenceOf ("\n", false, false), reason);
        const auto pathLine = shown.fromFirstOccurrenceOf ("\n", false, false);
        expect (pathLine.startsWith ("C:\\") && pathLine.contains (dots) && pathLine.endsWith (ko (" 세션.lmrec")), pathLine);

        beginTest ("a long name right under a drive keeps the drive, its start and its last word");
        const auto root = text::folderText (font, ko ("D:\\방송 녹음 아주 긴 이름의 레코딩 세션.lmrec"), 170);
        expect (root.startsWith ("D:\\") && root.contains (dots) && root.endsWith (ko (" 세션.lmrec"))
                && widthOf (root) <= 170 + rounding, root);
        const auto first = text::folderText (font, ko ("D:\\방송 녹음 내보내기 아주 긴 이름 첫째"), 150);
        const auto second = text::folderText (font, ko ("D:\\방송 녹음 내보내기 아주 긴 이름 둘째"), 150);
        expect (first.contains (dots) && first.endsWith (ko (" 첫째")) && second.endsWith (ko (" 둘째")), first + " / " + second);

        beginTest ("a deeper path keeps the drive, the last folders that fit and the file name's end");
        const auto shortened = text::folderText (font, deep, 260);
        expect (shortened.startsWith ("C:\\") && shortened.contains (dots) && shortened.endsWith (ko (" 세션.lmrec"))
                && widthOf (shortened) <= 260 + rounding, shortened);
        expectEquals (text::folderText (font, ko ("C:\\짧은\\a.lmrec"), 400), ko ("C:\\짧은\\a.lmrec"));

        beginTest ("녹음 모니터's output pair keeps its number whole: the channel name gives way first, then the pair stands alone");
        {   // review 2026-12-10: a narrow window showed '3-4  OUT 2' as '… 2'
            const auto value = ko ("3-4  Line Out 3");
            expectEquals (text::pairValueText (font, value, widthOf (value)), value);
            for (int width = widthOf (value) - 1; width >= widthOf ("3-4"); --width)
            {
                const auto shown = text::pairValueText (font, value, width);
                expect (shown.startsWith ("3-4") && widthOf (shown) <= width + rounding
                            && (shown == "3-4" || (shown.startsWith ("3-4  Lin") && shown.endsWith (dots))),
                        juce::String (width) + ": " + shown);
            }
            expectEquals (text::pairValueText (font, value, widthOf ("3-4") - 1), juce::String());
            expectEquals (text::pairValueText (font, "11-12", widthOf ("11-12")), juce::String ("11-12"));
            expectEquals (text::pairValueText (font, "11-12", widthOf ("11-12") - 1), juce::String());
            expectEquals (text::pairValueText (font, ko ("기본"), 400), ko ("기본"));
            expectEquals (text::pairValueText (font, ko ("메인 마이크 콘덴서 왼쪽"), 80),
                          text::middleText (font, ko ("메인 마이크 콘덴서 왼쪽"), 80));
        }
    }
};
static StudioTextTests studioTextTests;
}
}
