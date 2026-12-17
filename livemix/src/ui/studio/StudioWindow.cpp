#include "StudioWindow.h"

#include "MixDocument.h"
#include "MixEngine.h"
#include "StudioExportWindow.h"
#include "StudioKeys.h"
#include "StudioMenuItem.h"
#include "LiveMixSettings.h"
#include "GlobalHotkeys.h"
#include "studio/StudioImport.h"
#include "StudioToolbar.h"
#include "StudioTrackHeaders.h"

#include <algorithm>
#include <utility>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <imm.h>
#endif

namespace gocue::livemix::studio
{
namespace
{
constexpr int firstWidth = 1200, firstHeight = 800, minWidth = 820, minHeight = 420;
constexpr double trackSizeStep = 1.5;   // 트랙 크기 + / −: each click, every region this much taller / shorter

/** The window takes keys, not text: with Korean input on 한, Windows' input method took G / H / R into a syllable
    before the window saw the key, and they did nothing (gom 2026-12-10 "한영 상태에서도 확대 축소"). JUCE turns the
    input method off only after a text box had the focus; this window has none, so it is turned off here. */
void keysNotText (juce::Component& window)
{
   #if JUCE_WINDOWS
    if (auto* peer = window.getPeer())
        if (peer->findCurrentTextInputTarget() == nullptr)
            ImmAssociateContext (static_cast<HWND> (peer->getNativeHandle()), nullptr);
   #else
    juce::ignoreUnused (window);
   #endif
}

/** An output pair the way the main window's pickers write it: '3-4', and the device's name for its first channel. */
juce::String pairText (int first, const juce::StringArray& names = {})
{
    auto text = juce::String (first + 1) + "-" + juce::String (first + 2);
    if (first >= 0 && first < names.size() && names[first].isNotEmpty())
        text += "  " + names[first];
    return text;
}
}

//==============================================================================
class StudioWindow::Content : public juce::Component, public juce::MenuBarModel, private juce::Timer
{
public:
    Content (StudioWindow& w, StudioController& c, StudioEngine& e, LiveMixSettings& prefs)
        : owner (w), controller (c), engine (e), settings (prefs), menuBar (this), timeline (c, e), headers (c, timeline), vscroll (timeline),
          bottom (timeline)
    {
        for (auto* child : { static_cast<juce::Component*> (&menuBar), static_cast<juce::Component*> (&toolbar),
                             static_cast<juce::Component*> (&headers), static_cast<juce::Component*> (&timeline),
                             static_cast<juce::Component*> (&vscroll), static_cast<juce::Component*> (&bottom) })
            addAndMakeVisible (child);

        addAndMakeVisible (importMenu);
        addAndMakeVisible (markerMenu);
        timeline.finishMarkerNameOnClicksIn (*this);   // a click on any part of the window keeps a name being typed
        markerMenu.onClick = [this] { exportMarkers(); };
        importMenu.onClick = [this] { importAudio(); };
        controller.onImportProgress = [this] (int percent, const juce::String& warnings)
        {
            if (percent < 0) toolbar.showMessage (warnings, warnings.isNotEmpty());
            else toolbar.showMessage (trf ("오디오 불러오는 중 {0}%", juce::String (percent)), false, true);
        };
        toolbar.onStop = [this] { controller.stopTransport(); };
        toolbar.onPlay = [this]
        {
            if (! controller.isPlaying())
                togglePlay();
        };
        toolbar.onRecord = [this] { record(); };
        headers.onWarning = [this] (const juce::String& text) { showWarning (text); };
        toolbar.onExport = [this] { owner.exportWindow->open (&owner); };
        toolbar.onCollabSource = [this] (StudioEngine::CollabSource source)
        {
            controller.setCollabSource (source);
            toolbar.setCollabSource (controller.getCollabSource());
        };
        toolbar.onReturnToStart = [this] (bool on)
        {
            controller.setReturnToStart (on);
            toolbar.setReturnToStart (controller.getReturnToStart());
        };
        toolbar.onTrackSize = [this] (bool bigger) { sizeTracks (bigger); };
        toolbar.onWaveSize = [this] (bool bigger) { bottom.scaleWaves (bigger); };
        bottom.onWavesChanged = [this] { showWaveSize(); };
        toolbar.onPlaybackMonitor = [this] (juce::Component& button) { showPlaybackMonitorMenu (button); };
        timeline.onViewChanged = [this]
        {
            headers.repaint();
            vscroll.repaint();
            bottom.repaint();
        };
        engine.getPeaks().onChange = [this] { peaksChanged = true; };

        setOpaque (true);
        setWantsKeyboardFocus (true);   // the edit keys and Space; no child takes the keyboard
        showWaveSize();
        refresh();
    }

    ~Content() override
    {
        stopTimer();
        controller.onImportProgress = {};
        engine.getPeaks().onChange = {};
        menuBar.setModel (nullptr);
    }

    void opened()
    {
        refresh();
        timeline.revealPlayhead();
        startTimerHz (30);
        grabKeyboardFocus();
    }

    /** What is being typed into the session (a marker's name) kept, before the session is saved, closed or replaced. */
    void finishEdits() { timeline.finishMarkerName(); }

    void closed()
    {
        stopTimer();
        spaceHeld = false;
    }

    /** Anything shown changed (the controller's onChanged). */
    void refresh()
    {
        toolbar.setTransport (controller.isPlaying(), controller.isRecording());
        toolbar.setCollabSource (controller.getCollabSource());
        toolbar.setReturnToStart (controller.getReturnToStart());
        showPlaybackMonitor();
        timeline.contentChanged();   // the view stays inside the session; the headers and the bars follow
        headers.contentChanged();
        updateTitle();
        owner.exportWindow->refresh();
    }

    void showWarning (const juce::String& text)
    {
        toolbar.showMessage (text, true);
    }

    /** The main window's rule: a session with a file is saved; one never saved asks 저장 / 저장 안 함 / 취소. Going on
        without saving drops the changes - a new session; the recorded files stay in their folder. */
    void withSessionSecured (std::function<void()> action, std::function<void()> cancelled = {})
    {
        finishEdits();
        if (! controller.isDirty())
        {
            action();
            return;
        }

        juce::Component::SafePointer<Content> safe (this);
        const auto dropChanges = [safe]
        {
            if (safe == nullptr)
                return false;
            safe->owner.discardChanges();
            return true;
        };
        // A backup goes into its session file only on 저장: closing must not put an older state over the session.
        const bool fromBackup = controller.isFromBackup();
        if (controller.hasFile() && ! fromBackup)
        {
            const auto result = controller.save();
            refresh();
            if (result.wasOk())
            {
                action();
                return;
            }

            auto* alert = new juce::AlertWindow (tr ("저장 실패"),
                                                 trf ("레코딩 세션을 저장하지 못했습니다:\n{0}\n\n저장하지 않은 변경을 버리고 계속할까요?", result.getErrorMessage()),
                                                 juce::MessageBoxIconType::WarningIcon, this);
            alert->addButton (tr ("버리고 계속"), 1);
            alert->addButton (tr ("취소"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
            alert->enterModalState (true, juce::ModalCallbackFunction::create ([action, cancelled, dropChanges] (int r)
            {
                if (r == 1 && dropChanges())
                    action();
                else if (cancelled)
                    cancelled();
            }), true);
            return;
        }

        // '레코딩 세션' in the title and text: quitting with both unsaved asks twice, and the two must not look alike.
        // One sentence a line: the box balances its lines by width and broke a word in two ('않았습 / 니다').
        const auto question = fromBackup
            ? trf ("레코딩 세션 \"{0}\"에 저장하지 않은 변경이 있습니다.\n저장하시겠습니까?", controller.getDisplayName())
            : tr ("이 레코딩 세션은 아직 파일로 저장되지 않았습니다.\n저장할까요?");
        auto* alert = new juce::AlertWindow (tr ("저장하지 않은 레코딩 세션"), question, juce::MessageBoxIconType::QuestionIcon, this);
        alert->addButton (tr ("저장"), 1, juce::KeyPress (juce::KeyPress::returnKey));
        alert->addButton (tr ("저장 안 함"), 2);
        alert->addButton (tr ("취소"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
        alert->enterModalState (true, juce::ModalCallbackFunction::create ([safe, action, cancelled, dropChanges] (int r)
        {
            if (safe == nullptr || r == 0)
            {
                if (cancelled)
                    cancelled();
                return;
            }
            if (r == 2)
            {
                if (dropChanges())
                    action();
                return;
            }
            const auto then = [safe, action, cancelled] (bool saved)
            {
                if (safe != nullptr && saved)
                    action();
                else if (cancelled)
                    cancelled();
            };
            if (safe->controller.isFromBackup()) safe->save (then);   // into its session file, as Ctrl+S
            else safe->saveAs (then);
        }), true);
    }

    //==============================================================================
    void paint (juce::Graphics& g) override
    {
        g.fillAll (look::laneFace);
    }

    /** The toolbar's narrowest (its status line keeps room for why a take did not start). */
    int minimumWidth() const { return toolbar.minimumWidth(); }

    void resized() override
    {
        auto r = getLocalBounds();
        menuBar.setBounds (r.removeFromTop (look::menuHeight));
        importMenu.placeAfter (getMenuBarNames());
        {
            auto names = getMenuBarNames();
            names.add (importMenu.getTitle());
            markerMenu.placeAfter (names);
        }
        toolbar.setBounds (r.removeFromTop (look::toolbarHeight));
        bottom.setBounds (r.removeFromBottom (look::bottomHeight));
        headers.setBounds (r.removeFromLeft (look::headerWidth));
        vscroll.setBounds (r.removeFromRight (look::scrollWidth));
        timeline.setBounds (r);
    }

    bool keyPressed (const juce::KeyPress& key) override
    {
        using Key = juce::KeyPress;
        constexpr int ctrl = juce::ModifierKeys::commandModifier, shift = juce::ModifierKeys::shiftModifier,
                      alt = juce::ModifierKeys::altModifier;

        auto* focus = juce::Component::getCurrentlyFocusedComponent();
        if (dynamic_cast<juce::TextInputTarget*> (focus) || (focus && focus->findParentComponentOfClass<juce::TextEditor>()))
            return false;
        if (key.getKeyCode() == Key::spaceKey && ! key.getModifiers().isAnyModifierKeyDown())
        {
            if (! std::exchange (spaceHeld, true))   // a held Space repeats: one toggle per press
                togglePlay();
            return true;
        }

        const auto recordKey = Key::createFromDescription (settings.getStudioRecordHotkey());
        const Key pressed (key.getKeyCode(), key.getModifiers().withoutMouseButtons(), 0);
        if (recordKey.isValid() && GlobalHotkeys::withNumberPad (pressed) == recordKey)
        {
            if (! controller.isRecording()) record();
            return true;
        }
        // the number pad's Enter: a marker at the playhead (Pro Tools' key, gom 2026-12-17 마커), named at once while
        // it plays or records; JUCE reports both Enters alike, the hook tells them apart
        if (key == Key (Key::returnKey) && returnKeys.lastReturnWasNumberPad())
        {
            timeline.addMarker();
            return true;
        }
        // Enter: to the start of the timeline (gom 2026-12-14). Playback stops there; a take runs on.
        if (key == Key (Key::returnKey))
        {
            if (! controller.isRecording())
            {
                if (controller.isPlaying()) togglePlay();
                controller.setPlayhead (0);
                timeline.revealPlayhead();
            }
            return true;
        }
        // the view: G / H along the time (gom 2026-12-09), Ctrl+Alt+[ / ] the waveforms' height (Pro Tools' keys)
        if (key == Key ('g', 0, 0)) { timeline.zoom (0.5); return true; }
        if (key == Key ('h', 0, 0)) { timeline.zoom (2.0); return true; }
        if (key == Key ('[', ctrl | alt, 0)) { bottom.scaleWaves (false); return true; }
        if (key == Key (']', ctrl | alt, 0)) { bottom.scaleWaves (true); return true; }

        if (key == Key ('n', ctrl, 0)) { owner.chooseSessionFolder (&owner); return true; }
        if (key == Key ('s', ctrl, 0)) { save(); return true; }
        if (key == Key ('s', ctrl | shift, 0)) { saveAs ({}); return true; }

        // the edits wait while a take runs; copying changes nothing, so it still works
        const auto edit = [this] (bool (StudioController::*command)())
        {
            if (! controller.isRecording())
                (controller.*command)();
            return true;
        };
        if (key == Key ('c', ctrl, 0)) { controller.copy(); return true; }
        if (key == Key ('e', ctrl, 0)) return edit (&StudioController::split);
        if (key == Key ('x', ctrl, 0)) return edit (&StudioController::cut);
        if (key == Key ('v', ctrl, 0)) return edit (&StudioController::paste);
        if (key == Key (Key::deleteKey) || key == Key (Key::backspaceKey)) return edit (&StudioController::remove);
        if (key == Key ('z', ctrl, 0)) return edit (&StudioController::undo);
        if (key == Key ('z', ctrl | shift, 0) || key == Key ('y', ctrl, 0)) return edit (&StudioController::redo);
        return false;
    }

    bool keyStateChanged (bool) override
    {
        if (spaceHeld && ! juce::KeyPress::isKeyCurrentlyDown (juce::KeyPress::spaceKey))
            spaceHeld = false;
        return false;
    }

    void focusLost (FocusChangeType) override
    {
        spaceHeld = false;   // released elsewhere
    }

    /** 트랙 크기 + / −: every track's region a step taller or shorter, each from its own height (one dragged taller
        stays the tallest), within Track::minHeight..maxHeight. Like dragging a region's bottom edge it is saved with
        the session and is not an edit. gom 2026-12-10: "트랙크기가 확대 축소가아니라 리전 크기를 조절하는걸
        말한거야" - the time zoom stays on G / H and the bottom bar's + / −. */
    void sizeTracks (bool bigger)
    {
        std::vector<std::pair<juce::Uuid, int>> heights;   // first: setTrackHeight publishes the session each time
        for (const auto& track : controller.getSession().tracks)
            heights.emplace_back (track.id, track.height);
        for (const auto& [id, height] : heights)
            controller.setTrackHeight (id, juce::roundToInt (bigger ? height * trackSizeStep : height / trackSizeStep));
    }

    /** 파형 크기 + / − (gom 2026-12-10 "트랙크기 옆에 파형크기도 따로 넣고"), the bottom bar's two wave buttons and
        Ctrl+Alt+[ / ] all size the waveforms through the bottom bar; both bars dim what can go no further. */
    void showWaveSize()
    {
        const int scale = timeline.getWaveScale();
        toolbar.setWaveSizeLimits (scale < StudioTimeline::maxWaveScale, scale > 1);
    }

    /** 녹음 모니터: where the recorded regions play (gom 2026-12-10 "녹음 모니터 칸을 위에 하나 더 만들어 별도로 만지지
        않으면 "기본"으로 해놓고 (마이크 모니터랑 같은 장치)", then "asio 장치를 바꾸라는게 아니라 같은 asio 장치 내에서
        아웃풋을 다른걸 고르게 하라고"): 기본 is the mic monitor's output pair; another output pair of the same device takes
        only the playback. The collab send keeps the playback either way ("합방에 소리가 안들어가면 안돼"). Also on the
        timer: the device can change while the window is open. */
    void showPlaybackMonitor()
    {
        const int first = controller.getPlaybackOutput();
        const auto names = controller.getPlaybackOutputNames();
        const auto value = StudioWindow::playbackMonitorText (first, names);
        // a pair this device does not have (one with more outputs was picked before): the regions play on 기본
        const bool missing = first >= 0 && first + 1 >= names.size();
        toolbar.setPlaybackMonitor (value, missing,
                                    missing ? trf ("지금 장치에 {0}-{1} 출력이 없어 기본으로 재생합니다.", first + 1, first + 2)
                                            : first >= 0 ? value : juce::String());
    }

    void showPlaybackMonitorMenu (juce::Component& button)
    {
        auto menu = StudioWindow::playbackMonitorMenu (controller.getPlaybackOutput(), controller.getPlaybackOutputNames());
        juce::Component::SafePointer<Content> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&button).withMinimumWidth (button.getWidth()),
                            [safe] (int id)
        {
            if (safe != nullptr && id > 0)
                safe->pickPlaybackMonitor (id - 2);   // 1 = 기본 (-1), else the pair's first output + 2
        });
    }

    void pickPlaybackMonitor (int first)
    {
        if (controller.isRecording())   // a take started while the menu was open (the button is off during one)
            return;

        controller.setPlaybackOutput (first);
        showPlaybackMonitor();
    }

    void focusGained (FocusChangeType) override
    {
        keysNotText (owner);   // each time the window comes back, whatever happened to it meanwhile
    }

    //==============================================================================
    juce::StringArray getMenuBarNames() override
    {
        return { tr ("세션") };
    }

    juce::PopupMenu getMenuForIndex (int, const juce::String&) override
    {
        const bool free = ! controller.isRecording();
        const auto item = [free] (int id, const juce::String& text, const char* shortcut)
        {
            juce::PopupMenu::Item i (text);
            i.itemID = id;
            i.isEnabled = free;
            i.shortcutKeyDescription = shortcut;
            return i;
        };

        juce::PopupMenu menu;
        menu.addItem (item (1, tr ("새 세션"), "Ctrl+N"));
        menu.addItem (item (2, tr ("열기..."), ""));
        menu.addItem (item (3, tr ("저장"), "Ctrl+S"));
        menu.addItem (item (4, tr ("다른 이름으로 저장..."), "Ctrl+Shift+S"));
        return menu;
    }

    void menuItemSelected (int id, int) override
    {
        switch (id)
        {
            case 1: owner.chooseSessionFolder (&owner); break;
            case 2: openSession(); break;
            case 3: save(); break;
            case 4: saveAs ({}); break;
            default: break;
        }
    }

private:
    void timerCallback() override
    {
        toolbar.setTime ((double) controller.getPlayhead() / juce::jmax (1.0, controller.getSession().sampleRate));
        toolbar.setTransport (controller.isPlaying(), controller.isRecording());
        timeline.tick (std::exchange (peaksChanged, false));
        headers.tick();
        showPlaybackMonitor();   // repaints only when the value or the warning changes
        if (controller.isPlaying())
            bottom.repaint();   // a take lengthens what the bar scrolls over
        updateTitle();          // the * while a take runs
    }

    void updateTitle()
    {
        const auto title = tr ("레코딩") + " - " + controller.getDisplayName() + (controller.isDirty() ? " *" : "");
        if (owner.getName() != title)
            owner.setName (title);
    }

    void togglePlay()
    {
        toolbar.clearWarning();
        controller.togglePlay();
    }

    void record()
    {
        toolbar.clearWarning();
        controller.record();   // why not, if so, comes back through onMessage
    }

    void sessionOpenFailed (const juce::Result& result, juce::Component* over)
    {
        if (owner.isVisible()) showWarning (result.getErrorMessage());
        else juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon, tr ("레코딩"),
                                                     result.getErrorMessage(), {}, over && over->isShowing() ? over : nullptr);
    }

public:
    void chooseSessionFolder (juce::Component* over)
    {
        if (controller.isRecording()) return;
        // JUCE passes an existing directory to IFileDialog::SetFolder, with an empty SetFileName.
        chooser = std::make_unique<juce::FileChooser> (tr ("레코딩 저장 경로"), controller.getSessionChooserDirectory(),
                                                        juce::String(), true, false, over);
        juce::Component::SafePointer<Content> safe (this);
        juce::Component::SafePointer<juce::Component> parent (over);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [safe, parent] (const juce::FileChooser& fc)
        {
            const auto folder = fc.getResult();
            if (! safe) return;
            if (folder == juce::File())
            {
                if (safe->owner.isVisible()) safe->owner.open (parent);
                return;
            }
            const auto use = [safe, parent, folder]
            {
                if (! safe) return;
                safe->toolbar.clearWarning();   // what the last session's take left to say is not about this one
                const auto result = safe->controller.useFolder (folder, false);   // 새로 만들기: never an older session there
                if (result.failed())
                {
                    safe->sessionOpenFailed (result, parent);
                    return;
                }
                safe->timeline.setScrollY (0);
                safe->timeline.setStart (0.0);
                safe->owner.open (parent);
                safe->timeline.revealPlayhead();
            };
            if (safe->owner.isVisible()) safe->withSessionSecured (use);
            else use();
        });
    }

private:
    /** 마커 추출 (gom 2026-12-17 "마커 추출하면 타임라인으로 이쁘게 정리돼서 txt 파일로"): the markers as the company's
        timeline, one 'MM:SS : name' line each, into the txt the save dialog names - offered beside the exports. */
    void exportMarkers()
    {
        timeline.finishMarkerName();   // a name being typed goes into the txt too
        if (controller.getSession().markers.empty())
        {
            showWarning (tr ("추출할 마커가 없습니다."));
            return;
        }
        chooser = std::make_unique<juce::FileChooser> (tr ("마커 추출"), controller.getMarkerTimelineFile(), "*.txt");
        juce::Component::SafePointer<Content> safe (this);
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
                              [safe] (const juce::FileChooser& fc)
        {
            if (safe == nullptr)
                return;
            auto file = fc.getResult();
            if (file == juce::File())
                return;
            if (! file.hasFileExtension (".txt"))
            {
                file = file.withFileExtension (".txt");
                // the chooser warned about the name typed, not this one: never overwrite it unseen
                if (file.existsAsFile())
                {
                    safe->showWarning (trf ("같은 이름의 파일이 이미 있습니다 (확장자를 붙인 이름): {0}", file.getFullPathName()));
                    return;
                }
            }
            const auto result = safe->controller.writeMarkerTimeline (file);
            if (result.failed())
                safe->showWarning (result.getErrorMessage());
            else
                safe->toolbar.showMessage (trf ("마커 {0}개를 추출했습니다: {1}",
                                                juce::String ((int) safe->controller.getSession().markers.size()),
                                                file.getFullPathName()), false);   // where it went: the path's own line
        });
    }

    void importAudio()
    {
        if (controller.isRecording() || controller.isImporting()) return;
        chooser = std::make_unique<juce::FileChooser> (tr ("오디오 불러오기"), controller.getImportFolder(), StudioImport::wildcard());
        juce::Component::SafePointer<Content> safe (this);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles
                                | juce::FileBrowserComponent::canSelectMultipleItems, [safe] (const juce::FileChooser& fc)
        {
            if (safe && safe->owner.isVisible()) safe->controller.importAudio (fc.getResults());
        });
    }

    void openSession()
    {
        openSessionFile (controller.hasFile() ? controller.getFile().getParentDirectory() : controller.getLastSessionDirectory(),
                         &owner);
    }

    /** The open dialog at 'initial' (a folder, or a file there picked already). The window shows the session opened. */
    void openSessionFile (const juce::File& initial, juce::Component* over)
    {
        if (controller.isRecording())
            return;

        chooser = std::make_unique<juce::FileChooser> (tr ("세션 열기"), initial, juce::String ("*") + Session::fileExtension,
                                                        true, false, over);
        juce::Component::SafePointer<Content> safe (this);
        juce::Component::SafePointer<juce::Component> parent (over);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [safe, parent] (const juce::FileChooser& fc)
        {
            const auto file = fc.getResult();
            if (safe == nullptr)
                return;
            if (file == juce::File())
            {
                if (safe->owner.isVisible()) safe->owner.open (parent);
                return;
            }
            safe->openSelectedSession (file, parent);
        });
    }

public:
    void openSelectedSession (const juce::File& file, juce::Component* over)
    {
        juce::Component::SafePointer<Content> safe (this);
        juce::Component::SafePointer<juce::Component> parent (over);
        const auto use = [safe, parent, file]
        {
            if (safe == nullptr)
                return;
            safe->toolbar.clearWarning();   // what the last session's take left to say is not about this one
            const auto result = safe->controller.open (file);
            if (result.failed())
            {
                safe->sessionOpenFailed (result, parent);
                return;
            }
            safe->timeline.setScrollY (0);
            safe->owner.open (parent);
            safe->refresh();
            safe->timeline.revealPlayhead();
        };
        if (owner.isVisible()) withSessionSecured (use);
        else use();
    }

    /** 불러오기 (gom 2026-12-10 "기존꺼 불러오려면 세션폴더를 또지정해야됨"): the open dialog where the last session is,
        the newest session there picked already - 열기 (Enter) goes on with it. */
    void loadSession (juce::Component* over)
    {
        const auto folder = controller.getLastSessionDirectory();
        const auto sessions = folder.findChildFiles (juce::File::findFiles, false, juce::String ("*") + Session::fileExtension);
        const auto newest = std::max_element (sessions.begin(), sessions.end(), [] (const juce::File& a, const juce::File& b)
                                              { return a.getLastModificationTime() < b.getLastModificationTime(); });
        openSessionFile (newest != sessions.end() ? *newest : folder, over);
    }

    void save (std::function<void (bool)> then = {})
    {
        finishEdits();
        if (controller.isRecording())
        {
            if (then)
                then (false);
            return;
        }
        if (! controller.hasFile())
        {
            saveAs (std::move (then));
            return;
        }

        const auto result = controller.save();
        if (result.failed())
            showWarning (result.getErrorMessage());
        refresh();
        if (then)
            then (result.wasOk());
    }

    void saveAs (std::function<void (bool)> then)
    {
        finishEdits();
        if (controller.isRecording())
        {
            if (then)
                then (false);
            return;
        }

        // a new session goes into its working folder, where its takes already are
        auto folder = controller.hasFile() ? controller.getFile().getParentDirectory() : controller.getWorkingFolder();
        if (! folder.isDirectory())
            folder = folder.getParentDirectory();
        const auto suggested = folder.getChildFile (controller.getDisplayName() + Session::fileExtension);

        chooser = std::make_unique<juce::FileChooser> (tr ("세션 저장"), suggested, juce::String ("*") + Session::fileExtension);
        juce::Component::SafePointer<Content> safe (this);
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
                              [safe, then] (const juce::FileChooser& fc)
        {
            if (safe == nullptr)
                return;

            auto file = fc.getResult();
            if (file == juce::File())
            {
                if (then)
                    then (false);
                return;
            }

            if (! file.hasFileExtension (Session::fileExtension))
            {
                file = file.withFileExtension (Session::fileExtension);
                // the chooser warned about the name typed, not this one: never overwrite it unseen
                if (file.existsAsFile())
                {
                    safe->showWarning (trf ("같은 이름의 세션 파일이 이미 있습니다 (확장자를 붙인 이름): {0}", file.getFullPathName()));
                    if (then)
                        then (false);
                    return;
                }
            }

            const auto result = safe->controller.saveAs (file);
            if (result.failed())
                safe->showWarning (result.getErrorMessage());
            safe->refresh();
            if (then)
                then (result.wasOk());
        });
    }

private:
    StudioWindow& owner;
    StudioController& controller;
    StudioEngine& engine;
    LiveMixSettings& settings;
    juce::MenuBarComponent menuBar;
    StudioMenuItem importMenu { menuBar, tr ("오디오 불러오기"), "studio-menu-import" };
    // gom 2026-12-17: "2번으로 상단메뉴에박아" - the markers as a timeline txt, right after 오디오 불러오기
    StudioMenuItem markerMenu { menuBar, tr ("마커 추출"), "studio-menu-marker-export" };
    StudioToolbar toolbar;
    StudioTimeline timeline;
    StudioTrackHeaders headers;
    StudioVScroll vscroll;
    StudioBottomBar bottom;
    std::unique_ptr<juce::FileChooser> chooser;
    StudioReturnKeyHook returnKeys;   // the number pad's Enter (a marker) apart from the main one (to the start)
    bool spaceHeld = false, peaksChanged = false;
    juce::TooltipWindow tooltips { this, 700 };   // LiveMix has no app-wide one: this window's tips

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Content)
};

//==============================================================================
StudioWindow::StudioWindow (MixDocument& document, LiveMixSettings& settings)
    : DocumentWindow (tr ("레코딩"), look::laneFace, DocumentWindow::allButtons),
      controller (std::make_unique<StudioController> (document.getEngine().getStudio(), document, settings)),
      exportWindow (std::make_unique<StudioExportWindow> (*controller, settings))
{
    setUsingNativeTitleBar (true);
    content = new Content (*this, *controller, document.getEngine().getStudio(), settings);
    setContentOwned (content, false);
    setResizable (true, false);
    setResizeLimits (juce::jmax (minWidth, content->minimumWidth()), minHeight, 32768, 32768);
    setSize (firstWidth, firstHeight);

    controller->onChanged = [this] { content->refresh(); };
    controller->onMessage = [this] (const juce::String& text)
    {
        if (closingNotice != nullptr) *closingNotice = text;
        content->showWarning (text);
    };
}

StudioWindow::~StudioWindow()
{
    controller->onChanged = {};
    controller->onMessage = {};
    exportWindow.reset();
    clearContentComponent();
    // the controller goes last: it stops a take and waits for an export
}

StudioController& StudioWindow::getController() noexcept
{
    return *controller;
}

void StudioWindow::open (juce::Component* over)
{
    if (! placed)
    {
        placed = true;
        const auto& displays = juce::Desktop::getInstance().getDisplays();
        const auto* main = displays.getPrimaryDisplay();
        const auto around = over != nullptr ? over->getScreenBounds()
                                            : (main != nullptr ? main->userBounds.toNearestInt() : getScreenBounds());
        const auto frame = getPeer() != nullptr ? getPeer()->getFrameSize() : juce::BorderSize<int> (31, 8, 8, 8);
        if (const auto* display = displays.getDisplayForRect (around))
            setBounds (placeWithFrame ({ firstWidth, firstHeight }, around.getCentre(), display->userBounds.toNearestInt(), frame));
        else
            centreAroundComponent (over, firstWidth, firstHeight);
    }

    const bool wasVisible = isVisible();
    setVisible (true);
    keysNotText (*this);
    toFront (true);   // also out of the taskbar
    if (! wasVisible)
    {
        controller->windowOpened();
        content->opened();
    }
}

void StudioWindow::focusGained (FocusChangeType)
{
    if (content != nullptr && content->isShowing())
        content->grabKeyboardFocus();
}

void StudioWindow::closeButtonPressed()
{
    controller->cancelImport();
    juce::String notice;
    closingNotice = &notice;
    controller->stop();   // a take running becomes a region before anything is asked
    closingNotice = nullptr;
    controller->cancelPartnerRequests();   // no partner keeps sending raw sound while 저장 is asked
    juce::Component::SafePointer<StudioWindow> safe (this);
    content->withSessionSecured ([safe, notice]
    {
        if (safe == nullptr || ! safe->isVisible())
            return;
        safe->hideWindow();
        if (notice.isNotEmpty() && safe->onNoticeAfterClose)
            safe->onNoticeAfterClose (notice);
    });
}

juce::PopupMenu StudioWindow::sessionMenu()
{
    const auto icon = [] (const char* svg)
    {
        auto image = std::make_unique<juce::DrawablePath>();
        image->setPath (look::icon::path (svg));
        image->setFill (juce::Colours::transparentBlack);
        image->setStrokeFill (Palette::text);
        image->setStrokeType (juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        return image;
    };
    juce::PopupMenu menu;
    menu.addItem (juce::PopupMenu::Item (tr ("새로 만들기")).setID (1).setImage (icon (look::icon::folderPlus)));
    menu.addItem (juce::PopupMenu::Item (tr ("불러오기")).setID (2).setImage (icon (look::icon::folderOpen)));
    return menu;
}

juce::PopupMenu StudioWindow::playbackMonitorMenu (int chosen, const juce::StringArray& outputNames)
{
    juce::PopupMenu menu;
    menu.addItem (juce::PopupMenu::Item (tr ("기본")).setID (1).setTicked (chosen < 0));
    if (outputNames.size() >= 2 || chosen >= 0)
        menu.addSeparator();

    for (int first = 0; first + 1 < outputNames.size(); first += 2)   // as the main window's output pickers list them
        menu.addItem (juce::PopupMenu::Item (pairText (first, outputNames)).setID (first + 2).setTicked (first == chosen));

    if (chosen >= 0 && chosen + 1 >= outputNames.size())   // picked on a device with more outputs: kept, ticked and off
        menu.addItem (juce::PopupMenu::Item (pairText (chosen)).setID (chosen + 2).setEnabled (false).setTicked (true));
    return menu;
}

juce::String StudioWindow::playbackMonitorText (int chosen, const juce::StringArray& outputNames)
{
    return chosen < 0 ? tr ("기본") : pairText (chosen, outputNames);
}

void StudioWindow::showSessionMenu (juce::Component& item, juce::Component* over, std::function<void()> closed)
{
    juce::Component::SafePointer<StudioWindow> safe (this);
    juce::Component::SafePointer<juce::Component> parent (over);
    sessionMenu().showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&item),
                                 [safe, parent, closed = std::move (closed)] (int chosen)
    {
        if (closed)
            closed();
        if (safe == nullptr)
            return;
        if (chosen == 1)
            safe->chooseSessionFolder (parent.getComponent());
        else if (chosen == 2)
            safe->loadSession (parent.getComponent());
    });
}

void StudioWindow::chooseSessionFolder (juce::Component* over)
{
    content->chooseSessionFolder (over);
}

void StudioWindow::loadSession (juce::Component* over)
{
    content->loadSession (over);
}

void StudioWindow::openFromCommandLine (const juce::File& file, juce::Component* over)
{
    // The same session open in the window stays as it is (unsaved edits, the cursor). Closed, it is read again: a newer
    // copy may be over the file since, and a session opens with every ● off (gom 2026-12-10).
    if (controller->isRecording() || (isVisible() && controller->getOpenedFile() == file))
    {
        open (over);
        return;
    }
    if (isVisible())
        toFront (true);   // a save question or an open failure in the toolbar must be seen over the main window
    content->openSelectedSession (file, over);
}

void StudioWindow::pickPlaybackMonitor (int first)
{
    content->pickPlaybackMonitor (first);
}

void StudioWindow::hideWindow()
{
    controller->windowClosed();   // playback stops; the collab send goes back to the plugin sound
    content->closed();
    exportWindow->setVisible (false);
    setVisible (false);
}

void StudioWindow::mixChannelsChanged()
{
    if (isVisible())
        controller->syncChannels();
}

void StudioWindow::secureSession (std::function<void (bool)> then)
{
    content->finishEdits();   // a name being typed counts as a change to secure
    controller->cancelImport();
    controller->stop();   // a take running becomes a region first
    controller->cancelPartnerRequests();
    if (! controller->isDirty())
    {
        then (true);
        return;
    }
    open();
    content->withSessionSecured ([then] { then (true); }, [then] { then (false); });
}

void StudioWindow::saveSession (std::function<void (bool)> then)
{
    controller->stop();
    content->save (std::move (then));
}

void StudioWindow::discardChanges()
{
    if (isVisible()) hideWindow();
    controller->newSession();
}

} // namespace gocue::livemix::studio
