#pragma once

#include "AuxCard.h"
#include "ChainDrawer.h"
#include "ChannelCard.h"
#include "ControlServer.h"
#include "FxDrawer.h"
#include "GlobalHotkeys.h"
#include "LiveMixSettings.h"
#include "LoudnessWindow.h"
#include "CollabWindow.h"
#include "MasterCard.h"
#include "MixDocument.h"
#include "MuteGroups.h"
#include "ObsPluginInstaller.h"
#include "PluginGroupsWindow.h"
#include "PluginManagerWindow.h"
#include "PluginPreset.h"
#include "TopBar.h"
#include "TrackHotkeys.h"
#include "WebDavBackup.h"
#include "ui/PluginWindows.h"
#include "studio/StudioMenuItem.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <memory>
#include <vector>

namespace gocue::livemix
{
namespace collab { class CollabSession; class CollabPartnerDirectory; }
namespace studio { class StudioWindow; }

/** Injectable boundaries keep UI installer tests on temporary roots and avoid an actual UAC prompt. */
struct ObsPluginActions
{
    std::function<ObsPluginInstaller::Roots()> roots = ObsPluginInstaller::systemRoots;
    std::function<ObsPluginInstaller::Result (juce::String&)> elevate = ObsPluginInstaller::installElevated;
};

/** The window's content: top bar, the scrolling channel cards, the docked master, the drawers, the status bar.
    Everything the operator does goes through the document; the timer feeds the meters. */
class MainComponent : public juce::Component,
                      public juce::KeyListener,   // Ctrl+S / Ctrl+Shift+S / Ctrl+N, registered on the window
                      public juce::MenuBarModel,  // 세션 · 온라인 백업 · 설정 · 합방 · 도움말
                      private juce::Timer
{
public:
    MainComponent (MixDocument& document, LiveMixSettings& settings, ObsPluginActions obsActions = {});
    ~MainComponent() override;

    void setCollabSession (collab::CollabSession* session);
    collab::CollabSession* getCollabSession() const noexcept { return collabSession; }

    /** Session files. new / open first secure what is open (see withSessionSecured). */
    void newSession();
    void openSession (const juce::File& file);
    void openSessionDialog();
    bool saveSession();          // to the current file, or "save as" without one
    /** The save dialog; 'then (saved)' runs when it is over (false: cancelled or failed). */
    void saveSessionAs (std::function<void (bool saved)> then = nullptr);
    /** Opens the named mix and recording. Only a named .livemix suppresses restoring the last mix at startup. */
    bool openFromCommandLine (const juce::String& commandLine);
    /** Saves a dirty session that has a file (quitting, and right before a backup). True when nothing is lost:
        nothing to save, or saved. There is no timed autosave: a session is set up once and saved by hand. */
    bool saveIfDirty();
    /** Runs 'action' once the open session is safe to leave: a dirty session with a file is saved first (a failed save
        asks whether to go on without it), a dirty session without a file asks to save it, drop it, or stay. */
    void withSessionSecured (std::function<void()> action);
    /** Message thread: ask once before the installer runs; discarding waits for its shutdown request. */
    void askSaveBeforeUpdate (std::function<void (bool proceed)> reply);
    void applyUpdateDecisionBeforeQuit();
    /** Quitting: the LiveMix session secured (withSessionSecured), then the recording session (its window asks when
        it has unsaved changes, a take running stopped first) - then 'action'. A cancel anywhere stops there. */
    void secureBeforeQuit (std::function<void()> action);
    /** Shutdown's last save of the recording session, as saveIfDirty for the LiveMix one: only one with a file. */
    void saveRecordingIfDirty();
    /** The 레코딩 window (made on first use, kept hidden when closed). */
    studio::StudioWindow& getStudioWindow();
    /** A backup job (an upload, a listing, a download) is running: a quit would cut it. */
    bool isUploadingBackup() const noexcept { return backup.isBusy(); }
    /** Safe mode (Shift / --safe-mode): a session's device is not opened and plugins are not loaded. */
    void setSafeMode (bool on) noexcept { safeMode = on; }

    /** The audio device list changed (settings / hot-plug): refresh names and pickers. */
    void deviceChanged();
    /** The two mute groups and the mute-everything switches (the tray menu toggles the groups too). */
    MuteGroups& getMuteGroups() noexcept { return muteGroups; }
    /** A mute group's hotkey / tray item: its members muted or released. Nobody in it: nothing is muted, the status
        line says where the '뮤트그룹' marks are (and the FX panel opens for the FX group). */
    void toggleMuteGroup (MuteGroups::Group group);
    /** The top bar's 마이크 뮤트 / FX 뮤트 and their hotkeys: every mic / every FX muted, or released - the mute group
        is left as it is (its hotkey / tray item / Stream Deck key moves it). */
    void toggleMuteAll (MuteGroups::Group group);
    /** A global hotkey went off (GlobalHotkeys' id). */
    void hotkeyPressed (int id);

    static constexpr int allMicsHotkeyId = TrackHotkeys::lastMicFxId + 1;   // 마이크 전체 뮤트 (the top bar's 마이크 뮤트)
    static constexpr int allFxHotkeyId = TrackHotkeys::lastMicFxId + 2;     // FX 전체 뮤트
    static constexpr int firstPluginGroupWindowHotkeyId = allFxHotkeyId + 1;
    static constexpr int firstMasterPluginGroupHotkeyId = firstPluginGroupWindowHotkeyId + MixSession::maxPluginGroups;
    static_assert (TrackHotkeys::firstAuxId == firstMasterPluginGroupHotkeyId + MixSession::maxPluginGroups);
    static constexpr int lastHotkeyId = TrackHotkeys::lastId;
    /** The app owns the server. Detach stops it before this component's mute groups can be destroyed. */
    void attachControlServer (ControlServer*);
    void detachControlServer();
    ControlServer::Status getExternalControlStatus() const;
    /** Message-thread external control only; the hotkey path keeps its existing foreground handling. */
    ControlDispatcher::PluginGroupWindowsResponse controlPluginGroupWindows (const ControlDispatcher::PluginGroupWindowsRequest&);
    bool isApplyingSession() const noexcept { return hotkeysHeld > 0; }
    std::function<void (bool)> onExternalControlEnabled;
    /** The notice bar under the top bar, with a close button - never a modal dialog: a modal alert freezes the whole
        window (no resizing, no mic buttons) until it is dismissed, which is wrong for a live tool. Three lines that
        come and go on their own: the session note (the last open: its failure, or its warnings), the startup note
        (the audio device error until a device runs, or the safe-mode note), the save-failure note (until a save succeeds).
        The close button clears them all. An empty text clears that line. */
    void setSessionNote (const juce::String& text, bool error);
    void setStartupNote (const juce::String& text, bool error, bool safeModeNote);
    void hideNotice();
    void refreshAll();

    std::function<void()> onQuitRequested;
    std::function<void()> onRestartApp;
    std::function<void()> onToggleWindow;

    void resized() override;
    void paint (juce::Graphics& g) override;
    void parentHierarchyChanged() override;
    using juce::Component::keyPressed;
    bool keyPressed (const juce::KeyPress& key, juce::Component* origin) override;

    // MenuBarModel
    juce::StringArray getMenuBarNames() override;
    juce::PopupMenu getMenuForIndex (int topLevelMenuIndex, const juce::String& menuName) override;
    void menuItemSelected (int menuItemID, int topLevelMenuIndex) override;

private:
    enum class Drawer { none, chain, fx };

    void timerCallback() override;
    void startObsPluginCheck (bool installIfNeeded, bool allowElevation = false);
    void finishObsPluginCheck();
    void refreshObsStatus();
    void rebuildCards();
    void refreshValues();
    void layoutCards();
    void showDrawer (Drawer which);
    void openChainFor (PluginChain* chain, const juce::String& title);
    void addPluginTo (PluginChain* chain, const juce::String& title, juce::Component* anchor);
    void renameSessionDialog();
    void showAbout();
    void showBackupDialog();
    void showSettingsDialog();
    void registerHotkeys();      // from the settings; refused keys stay in the notice until retried or dismissed
    /** Only the mic / FX ON/OFF keys, for the numbers the session has now (its tracks changed). The notice changes
        only when what is refused changes: a refusal the operator closed is not brought back by a session open. */
    void registerTrackHotkeys();
    juce::StringArray applyTrackHotkeys();   // registers them and returns what was refused
    void setHotkey (juce::StringArray& failures, int id, const juce::String& description, const juce::String& what);
    void showHotkeyFailures();   // the notice line from both lists
    juce::StringArray fixedKeyFailures, trackKeyFailures;   // the last registration's refusals
    /** While one is alive the global hotkeys do nothing: a session (or its plugins) is going into the engine, and
        WM_HOTKEY arrives straight from the message loop - a plugin that pumps messages while it is built would
        otherwise let a keypress edit the incoming session against the graph still running. */
    class HotkeysHeld
    {
    public:
        explicit HotkeysHeld (MainComponent& c) : owner (c) { ++owner.hotkeysHeld; }
        ~HotkeysHeld() { --owner.hotkeysHeld; }

    private:
        MainComponent& owner;
        JUCE_DECLARE_NON_COPYABLE (HotkeysHeld)
    };
    /** The global hotkey of plugin group 'group' (0-based): that numbered group off / on across every mic channel. */
    void togglePluginGroupEverywhere (int group);
    void toggleMasterPluginGroup (int group);
    void togglePluginGroupWindows (int group);   // 0-based; editors only, including OFF groups
    static constexpr int firstPluginGroupHotkeyId = 4;   // 1 the mic mute group, 2 the FX mute group, 3 the window
    static_assert (TrackHotkeys::firstId == firstPluginGroupHotkeyId + MixSession::maxPluginGroups,
                   "the mic / FX ON/OFF hotkeys come right after the plugin groups'");
    /** How many mics, FX and auxes the session has: the ON/OFF keys registered are for these numbers. */
    std::array<int, 3> trackCounts() const
    {
        const auto& session = document.getSession();
        return { (int) session.channels.size(), (int) session.fx.size(), (int) session.auxes.size() };
    }
    std::array<int, 3> registeredTrackCounts { -1, -1, -1 };
    void layoutFxDrawer();       // the drawer's size inside its viewport
    void muteGroupsChanged();    // the top bar's switches, cards, drawer
    void showPluginManager();
    void showLoudnessWindow();   // the LUFS meter (the master card's button, the 설정 menu)
    void showCollabWindow();
    void showRecordingWindow();   // 간단 레코딩 (the master card's button)
    void showStudioWindow();      // 레코딩 (the menu bar, right of 도움말)
    /** The update installer's question about the recording session, after the LiveMix one; as askSaveBeforeUpdate. */
    void askSaveRecordingBeforeUpdate (std::function<void (bool proceed)> reply);
    void showPluginGroups (const juce::Uuid& channelId);   // a mic channel's plugin groups (the card's button)
    void chooseDevice (const juce::String& name);
    void reopenIfStopped (const juce::String& name);
    void deviceChosen();   // the operator picked a device / buffer: the session remembers it
    void loadSession (const juce::File& file);
    void openPendingCommandLineFiles();
    juce::String titleForChainOwner() const;
    void retitleOpenEditors();
    void askRemoveAux (const juce::Uuid& id);   // the aux card's menu: confirm, then its mics take the device input
    void revealCard (const juce::Component& card);   // scrolls the cards so a new one shows whole
    const juce::Component* chainOwnerCard() const;   // the mic or aux card whose chain the drawer shows (none: master, FX)
    void updateDeviceNames();
    juce::File defaultSessionFolder() const;
    void showStatus (const juce::String& text, bool error = false);
    void setSaveError (const juce::String& message);   // the save-failure line (empty = cleared)
    void refreshNotice();
    CardLayout layoutForWidth (int width) const;

    MixDocument& document;
    LiveMixSettings& settings;
    collab::CollabSession* collabSession = nullptr; // owned by the app, survives session-file changes
    MixEngine& engine;
    MuteGroups muteGroups { document };
    ControlServer* controlServer = nullptr;
    juce::Uuid sessionGeneration = document.getSessionGeneration();
    GlobalHotkeys hotkeys;
    int hotkeysHeld = 0;   // > 0: a session is going into the engine (see HotkeysHeld)
    PluginWindowManager windows;
    static void sendPluginWindowMouseInput();
    std::function<void()> preparePluginWindowForeground = sendPluginWindowMouseInput;   // replaceable in hidden-desktop tests
    WebDavBackup backup;
    std::unique_ptr<PluginManagerWindow> pluginManagerWindow;   // made on first use, hidden on close
    std::unique_ptr<LoudnessWindow> loudnessWindow;             // the same
    std::unique_ptr<CollabWindow> collabWindow;
    std::unique_ptr<RecordingWindow> recordingWindow;
    std::unique_ptr<collab::CollabPartnerDirectory> partnerDirectory;
    std::unique_ptr<studio::StudioWindow> studioWindow;          // made on first use, hidden on close
    std::unique_ptr<PluginGroupsWindow> pluginGroupsWindow;     // the same, showing one channel at a time
    bool safeMode = false;
    juce::StringArray faultedPlugins, stalledPlugins;   // told once each, kept in the notice until the session changes

    TopBar topBar;
    juce::MenuBarComponent menuBar;
    studio::StudioMenuItem studioMenuItem { menuBar, tr ("레코딩"), "menu-recording" };
    static constexpr int minCardsRoom = 250;   // the mics' viewport keeps at least this much height; the master folds to its strip before that
    int masterUnfoldedH = 0;                   // the master's full height at the last layout: a chain that grew or shrank lays out again, folded or not
    juce::Viewport viewport;
    juce::Component cardsHolder;
    std::vector<std::unique_ptr<ChannelCard>> cards;
    juce::TextButton addChannelButton;
    std::vector<std::unique_ptr<AuxCard>> auxCards;   // after the mics, before the add buttons
    juce::TextButton addAuxButton;
    MasterCard masterCard;
    ChainDrawer chainDrawer;
    FxDrawer fxDrawer;
    juce::Viewport fxDrawerViewport;   // the FX drawer scrolls when its content is taller than the window
    Drawer drawer = Drawer::none;
    juce::Uuid chainOwnerId = juce::Uuid::null();   // the channel / FX whose chain the drawer shows (null = master)
    bool chainIsFx = false;
    bool chainIsAux = false;
    juce::Label statusLeft, statusRight;
    juce::TextEditor noticeText;   // read-only: wraps by word, breaks a long token, scrolls when long
    std::unique_ptr<juce::ResizableCornerComponent> cornerGrip;   // a visible handle: the frame's own edge is thin (and hard to hit over remote desktop)
    juce::TextButton noticeClose { juce::String::fromUTF8 ("\xE2\x9C\x95") };
    bool noticeVisible = false, noticeIsError = false;
    juce::String sessionNote, startupNote, saveErrorNote;   // the lines of the bar (see setSessionNote)
    juce::String hotkeyErrorNote;   // registration failures survive session changes; a retry replaces this line
    juce::String pluginNote;    // plugins that faulted (dry from then on), accumulated until the bar is closed
    juce::String latencyNote;   // a plugin with latency in a mic chain
    bool sessionNoteIsError = false, startupNoteIsError = false, startupNoteIsSafeMode = false;
    int ticksUntilLatencyCheck = 0;
    juce::File pendingCommandLineFile, pendingRecordingFile;
    juce::StringArray inputNames, outputNames;
    juce::String statusText;
    double statusUntilMs = 0.0;
    double nextObsPollMs = 0.0;
    struct ObsInstallWork;
    ObsPluginActions obsPluginActions;
    RunningObsDetector runningObsDetector;
    std::shared_ptr<ObsInstallWork> obsInstallWork;
    bool obsInstallRequested = false, obsPluginCurrent = false;
    bool obsElevationRequested = false;
    bool obsNeedsRestart = false, obsRestartSawDisconnect = false;
    juce::String obsInstallNote;
    bool obsInstallError = false;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::Component::SafePointer<juce::AlertWindow> updateSaveDialog;
    bool updateSavePending = false, discardForUpdate = false, discardRecordingForUpdate = false;
    // LiveMix has no app-wide TooltipWindow: each window owns one (it shows only its own window's tips), so every
    // setTooltip() of the main window - top bar, cards, drawers - shows through this
    juce::TooltipWindow tooltips { this, 700 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};

} // namespace gocue::livemix
