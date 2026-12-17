#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>
#include <vector>

namespace gocue::livemix
{
class MixDocument;
class LiveMixSettings;
}

namespace gocue::livemix::studio
{
class StudioController;
class StudioExportWindow;

/** 레코딩 (gom 2026-12-09): the DVW edit window inside LiveMix - the mic channels (up to 8) recorded raw, before any
    plugin, and cut-edited (Ctrl+E, cut / copy / paste, delete, fades, the smart tool; nothing moves by itself), then
    exported one file per track. A window of its own, any size: the 세션 menu, the top bar (time, ■ ▶ ●, 합방으로 보낼
    소리, 트랙 크기, 파형 크기, 녹음 모니터, 내보내기), the track headers, the lanes and the bottom scroll bar. The main window owns it (made on first use)
    and keeps it, hidden, while LiveMix runs. */
class StudioWindow : public juce::DocumentWindow
{
public:
    StudioWindow (MixDocument&, LiveMixSettings&);
    ~StudioWindow() override;

    /** Shows the window in front, with the keyboard (Space stops a take at once); the first time 1200 x 800, centred
        on 'over' (LiveMix's window). Also used directly to secure unsaved changes on shutdown. */
    void open (juce::Component* over = nullptr);
    /** [레코딩] (gom 2026-12-10 "레코딩 누르면 세션 새로만들기 OR 불러오기 버튼이 나와야됨"; of the three shown, the menu:
        "C로가자"): sessionMenu() hanging from 'item'; the dialogs then go over 'over'. 'closed' when the menu goes away,
        an item picked or not. */
    void showSessionMenu (juce::Component& item, juce::Component* over, std::function<void()> closed = {});
    /** Its two items with Tabler's folder icons: 1 새로 만들기, 2 불러오기. */
    static juce::PopupMenu sessionMenu();

    /** 녹음 모니터's menu (gom 2026-12-10 "같은 asio 장치 내에서 아웃풋을 다른걸 고르게 하라고"): 기본 (the mic monitor's
        pair), then the output pairs of LiveMix's own device as the main window's output pickers list them ('3-4  Out 3').
        A chosen pair this device does not have stays listed, ticked and off. Item id: 1 = 기본, else first output + 2. */
    static juce::PopupMenu playbackMonitorMenu (int chosen, const juce::StringArray& outputNames);
    /** 녹음 모니터's value: 기본, or the output pair ('3-4  Out 3'). */
    static juce::String playbackMonitorText (int chosen, const juce::StringArray& outputNames);
    /** What picking an item in 녹음 모니터's menu does: the regions play on that output pair from now on (-1 = 기본). */
    void pickPlaybackMonitor (int first);
    /** 새로 만들기 (also 새 세션, Ctrl+N): a folder, then a new session in it - in a new dated folder there when the folder
        is not empty; an older session in it is never opened. The window shows it; cancelled, nothing changes. */
    void chooseSessionFolder (juce::Component* over);
    /** 불러오기: the open dialog in the last session's folder with the newest session there picked. */
    void loadSession (juce::Component* over);
    /** A double-click supplies the file. Keep the current edit in place for the same file or during a take. */
    void openFromCommandLine (const juce::File& file, juce::Component* over);

    /** The close button: a take running stops, then a session with unsaved changes is secured as for 새 세션 (a
        file: saved; never saved: 저장 / 저장 안 함 / 취소). 취소 keeps the window open. 저장 안 함 drops the changes
        (the recorded files stay in their folder) and the next opening shows a new session. */
    void closeButtonPressed() override;

    /** Back to the window (Alt+Tab, its title bar) with nothing inside to take the keys - a marker name kept as it
        lost them: the shortcuts go on working, not only after a click. */
    void focusGained (FocusChangeType) override;

    StudioController& getController() noexcept;

    /** The LiveMix session's mic channels changed (added, removed, renamed, stereo): the tracks follow. */
    void mixChannelsChanged();

    /** Before LiveMix quits: a take running stops; a recording session with unsaved changes is saved to its file, or
        the window shows and asks (one never saved: 저장 / 저장 안 함 / 취소). then (true) to go on, then (false) when
        cancelled - at once when nothing needs saving. */
    void secureSession (std::function<void (bool proceed)> then);

    /** Saves the session: to its file, or through the save dialog when it has none. A failure shows in the window's
        top bar. then (saved). */
    void saveSession (std::function<void (bool saved)> then);

    /** Drops the unsaved changes (the update installer's 아니오, once it asks LiveMix to quit): a new session. */
    void discardChanges();

    /** A take ended by the close button: what it left to say after the take (a partner's raw line cut out) goes to
        LiveMix's window too, as the recording window is gone. */
    std::function<void (const juce::String&)> onNoticeAfterClose;

private:
    class Content;
    void hideWindow();

    std::unique_ptr<StudioController> controller;
    std::unique_ptr<StudioExportWindow> exportWindow;
    Content* content = nullptr;   // owned by the window
    juce::String* closingNotice = nullptr;   // during the close button's stop: where its notice goes as well
    bool placed = false;
    juce::TooltipWindow tooltips { this, 700 };   // LiveMix has no app-wide one: this window's tips (a long track name)

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioWindow)
};

} // namespace gocue::livemix::studio
