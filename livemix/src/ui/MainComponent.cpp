#include "Localisation.h"
#include "MainComponent.h"
#include "CollabPartnerDirectory.h"

#include "BackupDialog.h"
#include "SettingsDialog.h"
#include "studio/StudioController.h"
#include "studio/StudioWindow.h"
#include "AudioBackends.h"
#include "app/Links.h"
#include "app/Updater.h"

#include <cmath>
#include <algorithm>
#include <atomic>
#include <utility>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace gocue::livemix
{

struct MainComponent::ObsInstallWork
{
    std::atomic<bool> complete { false };
    bool install = false, current = false, allowElevation = false;
    ObsPluginInstaller::Result result = ObsPluginInstaller::Result::failed;
    juce::String message;
};

MainComponent::MainComponent (MixDocument& doc, LiveMixSettings& s, ObsPluginActions obsActions)
    : document (doc), settings (s), engine (doc.getEngine()), topBar (doc), menuBar (this), masterCard (doc), chainDrawer (doc, windows), fxDrawer (doc),
      obsPluginActions (std::move (obsActions))
{
    setOpaque (true);
    addAndMakeVisible (menuBar);
    addAndMakeVisible (studioMenuItem);   // over the bar, after its menus
    studioMenuItem.onClick = [this] { showStudioWindow(); };
    addAndMakeVisible (topBar);

    viewport.setViewedComponent (&cardsHolder, false);
    viewport.setScrollBarsShown (true, false);
    addAndMakeVisible (viewport);

    addChannelButton.setButtonText (tr ("+ 마이크 채널 추가"));
    addChannelButton.setWantsKeyboardFocus (false);
    addChannelButton.setColour (juce::TextButton::buttonColourId, Palette::background);
    addChannelButton.onClick = [this]
    {
        const auto id = document.addChannel();

        if (id.isNull())
            showStatus (trf ("마이크 채널은 최대 {0}개입니다", juce::String (MixSession::maxChannels)), true);
        else
            for (auto& card : cards)
                if (card->getChannelId() == id)
                    revealCard (*card);   // above the aux cards it may land out of view
    };
    cardsHolder.addAndMakeVisible (addChannelButton);
    addAuxButton.setButtonText (tr ("+ 억스 채널 추가"));
    addAuxButton.setWantsKeyboardFocus (false);
    addAuxButton.setColour (juce::TextButton::buttonColourId, Palette::background);
    addAuxButton.onClick = [this]
    {
        const auto id = document.addAux();

        if (id.isNull())
            showStatus (trf ("억스 채널은 최대 {0}개입니다", juce::String (MixSession::maxAux)), true);
        else
            for (auto& card : auxCards)
                if (card->getAuxId() == id)
                    revealCard (*card);
    };
    cardsHolder.addAndMakeVisible (addAuxButton);

    addAndMakeVisible (masterCard);
    masterCard.onOpenChain = [this] { openChainFor (&engine.getMasterChain(), tr ("마스터")); };
    masterCard.onOpenPluginGroups = [this] { showPluginGroups (juce::Uuid::null()); };
    masterCard.onAddPlugin = [this] { addPluginTo (&engine.getMasterChain(), tr ("마스터"), &masterCard.getAddPluginButton()); };
    masterCard.onOpenLoudness = [this] { showLoudnessWindow(); };
    masterCard.onOpenRecording = [this] { showRecordingWindow(); };
    masterCard.onObsEnabled = [this] { startObsPluginCheck (true, true); };
    masterCard.onObsInstallRequested = [this] { startObsPluginCheck (true, true); };
    masterCard.onOpenPluginEditor = [this] (int slot)
    {
        auto& chain = engine.getMasterChain();

        if (slot < chain.getNumSlots() && chain.getSlot (slot).plugin != nullptr)
            windows.open (*chain.getSlot (slot).plugin, trf ("마스터 - {0}", chain.getSlot (slot).plugin->getName()));
    };

    addChildComponent (chainDrawer);
    chainDrawer.onClose = [this] { showDrawer (Drawer::none); };
    chainDrawer.onOpenPluginManager = [this] { showPluginManager(); };
    chainDrawer.onChainEdited = [this] { refreshValues(); };
    chainDrawer.onStatus = [this] (const juce::String& text, bool error) { showStatus (text, error); };
    chainDrawer.onPresetSaved = [this] { if (pluginManagerWindow != nullptr) pluginManagerWindow->refreshPresets(); };
    fxDrawerViewport.setViewedComponent (&fxDrawer, false);
    fxDrawerViewport.setScrollBarsShown (true, false);
    addChildComponent (fxDrawerViewport);
    fxDrawer.onClose = [this] { showDrawer (Drawer::none); };
    fxDrawer.onPreferredHeightChanged = [this] { if (drawer == Drawer::fx) layoutFxDrawer(); };
    fxDrawer.onOpenChain = [this] (const juce::Uuid& id)
    {
        if (const auto* f = document.getSession().findFx (id))
            openChainFor (engine.getFxChain (id), "FX " + f->name);
    };
    fxDrawer.onAddPlugin = [this] (const juce::Uuid& id)
    {
        if (const auto* f = document.getSession().findFx (id))
            addPluginTo (engine.getFxChain (id), "FX " + f->name, &fxDrawer.getAddPluginButton());
    };
    fxDrawer.onOpenPluginEditor = [this] (const juce::Uuid& id, int slot)
    {
        if (auto* chain = engine.getFxChain (id))
            if (slot < chain->getNumSlots() && chain->getSlot (slot).plugin != nullptr)
                windows.open (*chain->getSlot (slot).plugin, "FX - " + chain->getSlot (slot).plugin->getName());
    };

    topBar.onDeviceChosen = [this] (const juce::String& name) { chooseDevice (name); };
    topBar.onDeviceRepicked = [this] (const juce::String& name) { reopenIfStopped (name); };
    topBar.onDevicesWanted = [this] { updateDeviceNames(); };
    topBar.onFxPanel = [this] { showDrawer (drawer == Drawer::fx ? Drawer::none : Drawer::fx); };
    topBar.onPluginManager = [this] { showPluginManager(); };
    topBar.onMicMuteGroup = [this] { toggleMuteAll (MuteGroups::Group::mic); };
    topBar.onFxMuteGroup = [this] { toggleMuteAll (MuteGroups::Group::fx); };
    topBar.setMonitorState (settings.getMonitorOffButton(), settings.getMonitorOff());
    topBar.onMonitorOff = [this]
    {
        const bool off = ! settings.getMonitorOff();
        settings.setMonitorOff (off);
        settings.saveIfNeeded();
        engine.setMonitorMuted (off);
        topBar.setMonitorState (settings.getMonitorOffButton(), off);
        showStatus (off ? tr ("모니터링 꺼짐 (OBS로는 소리 계속)") : tr ("모니터링 켜짐"));
    };

    statusLeft.setFont (bodyFont (12.5f));
    statusLeft.setColour (juce::Label::textColourId, Palette::dimText);
    addAndMakeVisible (statusLeft);
    statusRight.setFont (bodyFont (12.5f));
    statusRight.setColour (juce::Label::textColourId, Palette::dimText);
    statusRight.setJustificationType (juce::Justification::centredRight);
    addAndMakeVisible (statusRight);

    noticeText.setMultiLine (true, true);
    noticeText.setReadOnly (true);
    noticeText.setCaretVisible (false);
    noticeText.setScrollbarsShown (true);
    noticeText.setPopupMenuEnabled (true);   // the text can be copied (a driver's error, a path)
    noticeText.setFont (bodyFont (14.0f));
    noticeText.setColour (juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
    noticeText.setColour (juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
    noticeText.setColour (juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
    noticeText.setColour (juce::TextEditor::shadowColourId, juce::Colours::transparentBlack);
    noticeText.setColour (juce::TextEditor::textColourId, Palette::text);
    addChildComponent (noticeText);
    noticeClose.setWantsKeyboardFocus (false);
    noticeClose.setTooltip (tr ("닫기"));
    noticeClose.onClick = [this] { hideNotice(); };
    addChildComponent (noticeClose);

    windows.onChainChanged = [this] (PluginChain&) { document.markDirty(); };
    windows.onWindowClosed = [this] (juce::AudioPluginInstance& plugin) { document.checkPluginState (plugin); };
    windows.setRememberWindowPositions (true);
    document.onChainRuntimeChanged = [this] (PluginChain& chain)
    {
        if (&chain == &engine.getMasterChain())
            masterCard.refresh();
        else
            for (auto& card : cards)
                if (engine.getChannelChain (card->getChannelId()) == &chain)
                    card->refresh();
        if (pluginGroupsWindow != nullptr)
            pluginGroupsWindow->refresh();
        if (chainDrawer.getChain() == &chain)
            chainDrawer.refresh();
    };
    engine.forEachChain ([this] (PluginChain& chain) { chain.setListener (&windows); });

    document.onStructureChanged = [this]
    {
        engine.forEachChain ([this] (PluginChain& chain) { chain.setListener (&windows); });
        rebuildCards();
        if (studioWindow != nullptr)
            studioWindow->mixChannelsChanged();   // a mic came, went or turned stereo: its track with it
        if (sessionGeneration != document.getSessionGeneration())
        {
            sessionGeneration = document.getSessionGeneration();
            muteGroups.reset();   // a new session is observed only after its runtime groups have been released
            if (document.getSession().master.sendToObs) startObsPluginCheck (true);
        }
        else
            muteGroups.apply();   // rebuilt nodes start unmuted: the groups' state goes back in

        if (registeredTrackCounts != trackCounts())
            registerTrackHotkeys();   // a mic / FX number came or went: its ON/OFF key with it

        SettingsDialog::tracksChanged();

        if (controlServer != nullptr)
            controlServer->documentChanged (ControlServer::ChangeKind::structure);
    };
    document.onValueChanged = [this]
    {
        refreshValues();
        if (studioWindow != nullptr)
            studioWindow->mixChannelsChanged();   // a renamed mic: its track's name
        SettingsDialog::tracksChanged();   // a renamed mic / FX: its ON/OFF row says so
        if (controlServer != nullptr)
            controlServer->documentChanged (ControlServer::ChangeKind::values);
    };

    muteGroups.onChanged = [this]
    {
        muteGroupsChanged();
        if (controlServer != nullptr)
            controlServer->muteGroupsChanged();
    };
    hotkeys.onHotkey = [this] (int id) { hotkeyPressed (id); };
    registerHotkeys();

    updateDeviceNames();
    rebuildCards();
    startObsPluginCheck (document.getSession().master.sendToObs);
    startTimerHz (30);
}

MainComponent::~MainComponent()
{
    stopTimer();
    hotkeys.onHotkey = nullptr;   // nothing of this window may be reached from a keypress while it is taken apart
    detachControlServer();   // also covers a window destroyed independently of the app's normal shutdown
    backup.cancel();
    SettingsDialog::closeIfOpen();
    BackupDialog::closeIfOpen();   // its content refers to the document and the backup thread
    pluginManagerWindow.reset();
    loudnessWindow.reset();
    collabWindow.reset();
    recordingWindow.reset();
    studioWindow.reset();   // stops a take and waits for an export
    partnerDirectory.reset();
    pluginGroupsWindow.reset();
    juce::ModalComponentManager::getInstance()->cancelAllModalComponents();   // open alerts refer to this window and its document
    windows.closeAll();
    engine.forEachChain ([] (PluginChain& chain) { chain.setListener (nullptr); });   // the window manager dies here: no chain may call it afterwards
    document.onStructureChanged = nullptr;
    document.onValueChanged = nullptr;
    document.onChainRuntimeChanged = nullptr;
}

void MainComponent::startObsPluginCheck (bool installIfNeeded, bool allowElevation)
{
    if (obsInstallWork != nullptr)
    {
        // An enable during the initial read-only check gets one install afterwards. Repeated enables while
        // installing do not queue another UAC prompt. Switching OFF still immediately stops the sender.
        if (installIfNeeded && ! obsInstallWork->install)
        {
            obsInstallRequested = true;
            obsElevationRequested = obsElevationRequested || allowElevation;
            masterCard.setObsInstalling (true);
        }
        return;
    }
    auto work = std::make_shared<ObsInstallWork>();
    work->install = installIfNeeded;
    work->allowElevation = allowElevation;
    obsInstallWork = work;
    masterCard.setObsInstalling (installIfNeeded);
    if (installIfNeeded)
    {
        obsInstallNote.clear();
        refreshNotice();
    }
    // The worker owns its inputs/results, never the component, engine or document. Closing the window can
    // discard its shared result immediately, even while Windows is displaying UAC or the helper is running.
    const bool started = juce::Thread::launch ([work, actions = obsPluginActions]
    {
        try
        {
            const auto roots = actions.roots();
            work->current = ObsPluginInstaller::isInstalledAndCurrent (roots);
            if (work->install)
            {
                // install() is a no-op for a current version except for cleaning retired DLLs after OBS exits.
                work->result = ObsPluginInstaller::install (roots, work->message);
                if (work->result == ObsPluginInstaller::Result::needsElevation && work->allowElevation)
                    work->result = actions.elevate (work->message); // exactly one retry, on this same worker
                work->current = ObsPluginInstaller::isInstalledAndCurrent (roots);
            }
        }
        catch (const std::exception& error)
        {
            work->message = trf ("OBS 플러그인을 설치하지 못했습니다: {0}", juce::String::fromUTF8 (error.what()));
            work->result = ObsPluginInstaller::Result::failed;
        }
        work->complete.store (true, std::memory_order_release);
    });
    if (! started)
    {
        work->message = tr ("OBS 플러그인을 설치하지 못했습니다: 설치 작업을 시작할 수 없습니다.");
        work->complete.store (true, std::memory_order_release);
    }
}

void MainComponent::finishObsPluginCheck()
{
    if (obsInstallWork == nullptr || ! obsInstallWork->complete.load (std::memory_order_acquire)) return;
    const auto work = std::move (obsInstallWork);
    obsPluginCurrent = work->current;
    if (obsInstallRequested)
    {
        obsInstallRequested = false;
        const bool allowElevation = std::exchange (obsElevationRequested, false);
        startObsPluginCheck (true, allowElevation);
        return;
    }
    masterCard.setObsInstalling (false);
    if (work->install)
    {
        using Result = ObsPluginInstaller::Result;
        if (work->result == Result::installedRestartObs)
        {
            obsNeedsRestart = true;
            obsRestartSawDisconnect = engine.getObsSender().readerState() == ObsSender::ReaderState::none;
        }
        obsInstallNote = work->result == Result::alreadyCurrent ? juce::String() : work->message;
        obsInstallError = work->result == Result::failed || work->result == Result::noBundledFiles || work->result == Result::obsBusyCloseIt;
        if (obsInstallNote.isNotEmpty()) showStatus (obsInstallNote, obsInstallError);
        refreshNotice();
    }
    refreshObsStatus();
}

void MainComponent::refreshObsStatus()
{
    const auto readers = engine.getObsSender().readerState();
    if (obsNeedsRestart)
    {
        if (readers == ObsSender::ReaderState::none) obsRestartSawDisconnect = true;
        else if (obsRestartSawDisconnect) obsNeedsRestart = false;
    }
    const auto sendError = document.getSession().master.sendToObs ? engine.getObsSender().getError() : juce::String();
    const auto advice = MasterCard::obsStatusFor (sendError, obsPluginCurrent, obsNeedsRestart, engine.isDeviceRunning(),
                                                 readers, runningObsDetector.scan());
    masterCard.setObsStatus (advice.status, advice.reason);
    // a folded master compares only folded heights: also re-check the unfolded one, or a status that got shorter
    // (OBS connected) would leave it folded although it fits again
    if (masterCard.getHeight() != masterCard.getPreferredHeight (masterCard.getWidth())
        || masterCard.getUnfoldedHeight (masterCard.getWidth()) != masterUnfoldedH)
        resized();
}

void MainComponent::attachControlServer (ControlServer* server)
{
    if (controlServer == server)
        return;

    detachControlServer();
    controlServer = server;
}

void MainComponent::detachControlServer()
{
    if (controlServer != nullptr)
        controlServer->stop();   // joins workers and invalidates queued message callbacks before MuteGroups dies

    controlServer = nullptr;
    onExternalControlEnabled = nullptr;
}

ControlServer::Status MainComponent::getExternalControlStatus() const
{
    return controlServer != nullptr ? controlServer->getStatus() : ControlServer::Status {};
}

//==============================================================================
void MainComponent::rebuildCards()
{
    const auto& session = document.getSession();
    std::vector<std::unique_ptr<ChannelCard>> next;

    for (const auto& c : session.channels)
    {
        std::unique_ptr<ChannelCard> card;

        for (auto& existing : cards)
            if (existing != nullptr && existing->getChannelId() == c.id)
                card = std::move (existing);

        if (card == nullptr)
        {
            card = std::make_unique<ChannelCard> (document, c.id);
            card->onOpenChain = [this] (const juce::Uuid& id)
            {
                if (const auto* ch = document.getSession().findChannel (id))
                    openChainFor (engine.getChannelChain (id), ch->name);
            };
            card->onAddPlugin = [this, anchor = card.get()] (const juce::Uuid& id)
            {
                if (const auto* ch = document.getSession().findChannel (id))
                    addPluginTo (engine.getChannelChain (id), ch->name, &anchor->getAddPluginButton());   // the menu next to the button
            };
            card->onRemove = [this] (const juce::Uuid& id)
            {
                juce::Component::SafePointer<MainComponent> safeThis (this);
                juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                                  .withIconType (juce::MessageBoxIconType::QuestionIcon)
                                                  .withTitle (tr ("채널 삭제"))
                                                  .withMessage (tr ("이 마이크 채널과 그 플러그인 설정이 지워집니다.\n삭제할까요?"))
                                                  .withButton (tr ("삭제"))
                                                  .withButton (tr ("취소")),
                                              [safeThis, id] (int result)
                {
                    if (safeThis != nullptr && result == 1)
                        safeThis->document.removeChannel (id);
                });
            };
            card->onOpenPluginEditor = [this] (const juce::Uuid& id, int slot)
            {
                if (auto* chain = engine.getChannelChain (id))
                    if (slot < chain->getNumSlots() && chain->getSlot (slot).plugin != nullptr)
                        if (const auto* ch = document.getSession().findChannel (id))
                            windows.open (*chain->getSlot (slot).plugin, ch->name + " - " + chain->getSlot (slot).plugin->getName());
            };
            card->onOpenPluginGroups = [this] (const juce::Uuid& id) { showPluginGroups (id); };
            card->setMuteState (muteGroups.isAllMuted (MuteGroups::Group::mic), muteGroups.isMuted (MuteGroups::Group::mic));
            cardsHolder.addAndMakeVisible (*card);
        }

        card->setDeviceChannels (inputNames, outputNames);
        card->refresh();
        next.push_back (std::move (card));
    }

    cards = std::move (next);
    std::vector<std::unique_ptr<AuxCard>> nextAux;

    for (const auto& a : session.auxes)
    {
        std::unique_ptr<AuxCard> card;

        for (auto& existing : auxCards)
            if (existing != nullptr && existing->getAuxId() == a.id)
                card = std::move (existing);

        if (card == nullptr)
        {
            card = std::make_unique<AuxCard> (document, a.id);
            card->onOpenChain = [this] (const juce::Uuid& id)
            {
                if (const auto* x = document.getSession().findAux (id))
                    openChainFor (engine.getAuxChain (id), x->name);
            };
            card->onAddPlugin = [this, anchor = card.get()] (const juce::Uuid& id)
            {
                if (const auto* x = document.getSession().findAux (id))
                    addPluginTo (engine.getAuxChain (id), x->name, &anchor->getAddPluginButton());
            };
            card->onRemove = [this] (const juce::Uuid& id) { askRemoveAux (id); };
            card->onOpenPluginEditor = [this] (const juce::Uuid& id, int slot)
            {
                if (auto* chain = engine.getAuxChain (id))
                    if (slot < chain->getNumSlots() && chain->getSlot (slot).plugin != nullptr)
                        if (const auto* x = document.getSession().findAux (id))
                            windows.open (*chain->getSlot (slot).plugin, x->name + " - " + chain->getSlot (slot).plugin->getName());
            };
            cardsHolder.addAndMakeVisible (*card);
        }

        card->setDeviceChannels (outputNames);   // its direct output pair; and re-reads the aux
        nextAux.push_back (std::move (card));
    }

    auxCards = std::move (nextAux);
    masterCard.setDeviceChannels (outputNames);
    fxDrawer.setDeviceChannels (outputNames);

    if (pluginGroupsWindow != nullptr)
        pluginGroupsWindow->refresh();   // its channel may be gone, its chain rebuilt
    topBar.setFxCount ((int) session.fx.size());
    topBar.refresh();
    fxDrawer.refresh();

    // the chain drawer follows its owner; an owner that is gone closes it
    if (drawer == Drawer::chain)
    {
        PluginChain* chain = chainOwnerId.isNull() ? &engine.getMasterChain()
                           : chainIsFx ? engine.getFxChain (chainOwnerId)
                           : chainIsAux ? engine.getAuxChain (chainOwnerId)
                                        : engine.getChannelChain (chainOwnerId);

        if (chain == nullptr)
            showDrawer (Drawer::none);
        else if (chain != chainDrawer.getChain())
            chainDrawer.setChain (chain, titleForChainOwner());   // the same owner, a rebuilt chain (a file was opened)
        else
        {
            chainDrawer.setOwnerTitle (titleForChainOwner());
            chainDrawer.refresh();
        }
    }

    retitleOpenEditors();
    layoutCards();
}

void MainComponent::refreshValues()
{
    muteGroups.apply();   // a '뮤트그룹' chip may have changed while its group is muted

    for (auto& card : cards)
        card->refresh();

    for (auto& card : auxCards)
        card->refresh();

    masterCard.refresh();

    if (masterCard.getUnfoldedHeight (masterCard.getWidth()) != masterUnfoldedH)
        resized();   // more or fewer chip rows: the master's height (folded or not), and the room above it

    fxDrawer.refresh();

    if (pluginGroupsWindow != nullptr)
        pluginGroupsWindow->refresh();
    layoutFxDrawer();
    topBar.refresh();
    topBar.setFxCount ((int) document.getSession().fx.size());

    if (drawer == Drawer::chain)
    {
        chainDrawer.setOwnerTitle (titleForChainOwner());
        chainDrawer.refresh();
    }

    retitleOpenEditors();
    layoutCards();
}

void MainComponent::retitleOpenEditors()
{
    // A renamed mic, aux or FX (a value change for a mic or FX, a structure change for an aux): its editors follow, also
    // those opened from a card chip or from the drawer before it moved on or closed.
    const auto retitle = [this] (PluginChain* chain, const juce::String& owner)
    {
        if (chain != nullptr)
            for (int i = 0; i < chain->getNumSlots(); ++i)
                if (auto* plugin = chain->getSlot (i).plugin.get())
                    windows.setTitleIfOpen (*plugin, owner + " - " + plugin->getName());
    };
    for (const auto& ch : document.getSession().channels)
        retitle (engine.getChannelChain (ch.id), ch.name);
    for (const auto& a : document.getSession().auxes)
        retitle (engine.getAuxChain (a.id), a.name);
    // An FX editor opened from its chain drawer carries the FX name; one opened from the FX drawer's chip keeps "FX - ".
    for (const auto& f : document.getSession().fx)
        if (auto* chain = engine.getFxChain (f.id))
            for (int i = 0; i < chain->getNumSlots(); ++i)
                if (auto* plugin = chain->getSlot (i).plugin.get())
                {
                    const auto open = windows.getTitleIfOpen (*plugin);
                    if (open.isNotEmpty() && open != "FX - " + plugin->getName())
                        windows.setTitleIfOpen (*plugin, "FX " + f.name + " - " + plugin->getName());
                }
}

void MainComponent::refreshAll()
{
    updateDeviceNames();
    rebuildCards();
}

CardLayout MainComponent::layoutForWidth (int width) const
{
    if (width >= ChannelCard::wideMinWidth + 40)
        return CardLayout::wide;

    if (width >= 800)
        return CardLayout::medium;

    return CardLayout::narrow;
}

void MainComponent::layoutCards()
{
    // Reserve the scrollbar gutter even when the default Viewport auto-hides it. Cards must not change width
    // (and wrap their chips differently) as the scrollbar appears, and the master shares their right edge.
    const int width = juce::jmax (100, viewport.getWidth() - viewport.getScrollBarThickness());
    const auto mode = layoutForWidth (width + 40);
    int y = 0;
    const int gap = 12;

    for (auto& card : cards)
    {
        card->setLayout (mode);
        const int h = card->getPreferredHeight (width);
        card->setBounds (0, y, width, h);
        y += h + gap;
    }

    for (auto& card : auxCards)
    {
        card->setLayout (mode);
        const int h = card->getPreferredHeight (width);
        card->setBounds (0, y, width, h);
        y += h + gap;
    }

    // the two add buttons share the row: a mic channel, or an aux that feeds mic channels
    const int half = (width - gap) / 2;
    addChannelButton.setBounds (0, y, half, 56);
    addAuxButton.setBounds (width - half, y, half, 56);
    // 설정 '채널 추가 버튼 잠금' (gom 2026-12-14): both greyed out, so a stray click adds no mic or aux channel
    const bool locked = settings.getChannelAddLock();
    addChannelButton.setEnabled (! locked && (int) cards.size() < MixSession::maxChannels);
    addAuxButton.setEnabled (! locked && (int) auxCards.size() < MixSession::maxAux);
    const auto lockTip = locked ? tr ("채널 추가 버튼 잠금") : juce::String();   // greyed out: say why
    addChannelButton.setTooltip (lockTip);
    addAuxButton.setTooltip (locked || addAuxButton.isEnabled() ? lockTip
                                                                : trf ("억스 채널은 최대 {0}개입니다", MixSession::maxAux));
    y += 56;
    cardsHolder.setSize (width, juce::jmax (1, y));
}

void MainComponent::resized()
{
    auto area = getLocalBounds();
    menuBar.setBounds (area.removeFromTop (30));
    studioMenuItem.placeAfter (getMenuBarNames());
    topBar.setBounds (area.removeFromTop (topBar.preferredHeight (getWidth())));   // two or three rows in a narrow window

    if (noticeVisible)
    {
        // the height the text really takes at this width (measured by the editor itself, no scrollbar), up to about
        // five lines; a longer notice scrolls. The close button sits on the right.
        // the width it is placed at below (the close button's 48, then 16 a side): measured 4 px wider, a line that just
        // fitted wrapped once more where it sits and its last line was cut, the scrollbar being off
        const int textWidth = juce::jmax (100, area.getWidth() - 48 - 32);
        const int maxTextHeight = 128;   // about five lines
        noticeText.setScrollbarsShown (false);
        noticeText.setBounds (16, area.getY() + 7, textWidth, 1);   // lays the text out at this width
        const int needed = noticeText.getTextHeight() + 6;
        const int textHeight = juce::jlimit (26, maxTextHeight, needed);
        noticeText.setScrollbarsShown (needed > maxTextHeight);
        auto bar = area.removeFromTop (textHeight + 14);
        noticeClose.setBounds (bar.removeFromRight (48).reduced (7, juce::jmax (0, (bar.getHeight() - 34) / 2)));
        noticeText.setBounds (bar.reduced (16, 7));
    }

    noticeText.setVisible (noticeVisible);
    noticeClose.setVisible (noticeVisible);
    auto status = area.removeFromBottom (30);
    const bool narrowStatus = getWidth() < 700;   // portrait: a short tray hint, the rest of the line for the status
    const bool showTray = settings.getMinimiseToTray() && (! narrowStatus || (! settings.getCloseAsk() && settings.getCloseToTray()));
    statusRight.setText (showTray ? (narrowStatus ? tr ("최소화·X → 트레이") : tr ("최소화하면 트레이에서 계속 동작합니다"))
                                  : juce::String(), juce::dontSendNotification);
    auto statusR = status.reduced (16, 0);
    statusR.removeFromRight (18);   // room for the grip
    statusRight.setBounds (statusR.removeFromRight (narrowStatus ? 124 : statusR.getWidth() / 2));
    statusLeft.setBounds (statusR);

    if (cornerGrip != nullptr)
    {
        auto* window = findParentComponentOfClass<juce::ResizableWindow>();
        cornerGrip->setVisible (window != nullptr && ! window->isFullScreen());   // a maximised window is not dragged
        cornerGrip->setBounds (getLocalBounds().removeFromBottom (18).removeFromRight (18));
    }

    // a side column only when the cards keep a usable width beside it (780+); narrower, the drawer takes the whole width
    const bool sideDrawer = getWidth() >= 1100;
    const int drawerW = sideDrawer ? juce::jmin (440, juce::jmax (320, getWidth() / 3)) : getWidth();
    const auto drawerArea = area.withLeft (getWidth() - drawerW);   // the right edge, over the cards and the master
    chainDrawer.setBounds (drawerArea);
    fxDrawerViewport.setBounds (drawerArea);
    chainDrawer.setVisible (drawer == Drawer::chain);
    fxDrawerViewport.setVisible (drawer == Drawer::fx);

    if (drawer == Drawer::fx)
        layoutFxDrawer();   // (a hidden drawer is laid out when it opens)

    if (drawer != Drawer::none && sideDrawer)
        area.setRight (getWidth() - drawerW);

    // the master takes its full form only while the mics keep a card's worth of room; otherwise it folds to a strip
    const int cardWidth = area.getWidth() - 32
                          - (layoutForWidth (area.getWidth()) == CardLayout::narrow ? 0 : viewport.getScrollBarThickness());
    masterCard.setStrip (false);
    masterUnfoldedH = masterCard.getPreferredHeight (cardWidth);   // includes wrapped chips, OBS status and source hint
    int masterH = masterUnfoldedH;
    const int masterMargin = 16;   // 8 px above and below in every form

    if (area.getHeight() - (masterH + masterMargin) - 24 < minCardsRoom)   // 24: the viewport's margins below
    {
        masterCard.setStrip (true);
        masterH = masterCard.getPreferredHeight (cardWidth);
    }

    auto masterArea = area.removeFromBottom (masterH + masterMargin);
    masterCard.setBounds (masterArea.getX() + 16, masterArea.getY() + 8, cardWidth, masterH);
    viewport.setBounds (area.reduced (16, 12));
    layoutCards();
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (Palette::background);

    if (noticeVisible)
    {
        auto bar = noticeText.getBounds().getUnion (noticeClose.getBounds()).expanded (16, 7).withX (0).withWidth (getWidth());
        g.setColour (noticeIsError ? Palette::danger.withAlpha (0.18f) : Palette::accent.withAlpha (0.18f));
        g.fillRect (bar);
        g.setColour (noticeIsError ? Palette::danger : Palette::accent);
        g.fillRect (bar.removeFromLeft (4));
    }
    auto status = getLocalBounds().removeFromBottom (30);
    g.setColour (Palette::bar);
    g.fillRect (status);
    g.setColour (Palette::line);
    g.fillRect (status.removeFromTop (1));
    g.fillRect (juce::Rectangle<int> (0, masterCard.getY() - 8, viewport.getRight() + 16, 1));   // above the master, whatever its height
}

//==============================================================================
void MainComponent::showDrawer (Drawer which)
{
    if (which != Drawer::chain && chainDrawer.getChain() != nullptr)
        chainDrawer.setChain (nullptr, {});   // a closed drawer keeps no chain: nothing deferred may reach one that is gone

    // a side drawer narrows the cards and they grow taller (and shrink back when it closes): the card whose chain the drawer
    // shows keeps its place on screen while it is in view - opening the drawer from a card near the end of the list, or
    // closing it again, does not slide the card being worked on away. The master and FX chains have no card: nothing moves.
    const juce::Component* anchor = drawer == Drawer::chain || which == Drawer::chain ? chainOwnerCard() : nullptr;
    if (anchor != nullptr && ! viewport.getViewArea().intersects (anchor->getBounds()))
        anchor = nullptr;
    const int anchorOffset = anchor != nullptr ? anchor->getY() - viewport.getViewPositionY() : 0;

    drawer = which;
    resized();

    if (anchor != nullptr)
        viewport.setViewPosition (0, juce::jmax (0, anchor->getY() - anchorOffset));
}

void MainComponent::openChainFor (PluginChain* chain, const juce::String& title)
{
    if (chain == nullptr)
        return;

    chainOwnerId = juce::Uuid::null();
    chainIsFx = false;
    chainIsAux = false;

    for (const auto& c : document.getSession().channels)
        if (engine.getChannelChain (c.id) == chain)
            chainOwnerId = c.id;

    for (const auto& f : document.getSession().fx)
        if (engine.getFxChain (f.id) == chain)
        {
            chainOwnerId = f.id;
            chainIsFx = true;
        }

    for (const auto& a : document.getSession().auxes)
        if (engine.getAuxChain (a.id) == chain)
        {
            chainOwnerId = a.id;
            chainIsAux = true;
        }

    chainDrawer.setChain (chain, title);
    showDrawer (Drawer::chain);   // the owner card keeps its place on screen

    if (const auto* ownerCard = chainOwnerCard())
        revealCard (*ownerCard);   // and shows whole if it grew past the bottom
}

const juce::Component* MainComponent::chainOwnerCard() const
{
    if (chainOwnerId.isNull() || chainIsFx)
        return nullptr;   // the master's and the FX channels' chains: no card in the list

    for (const auto& card : cards)
        if (card->getChannelId() == chainOwnerId)
            return card.get();

    for (const auto& card : auxCards)
        if (card->getAuxId() == chainOwnerId)
            return card.get();

    return nullptr;
}

juce::String MainComponent::titleForChainOwner() const
{
    if (chainOwnerId.isNull())
        return tr ("마스터");

    if (chainIsFx)
    {
        if (const auto* f = document.getSession().findFx (chainOwnerId))
            return "FX " + f->name;
    }
    else if (chainIsAux)
    {
        if (const auto* a = document.getSession().findAux (chainOwnerId))
            return a->name;
    }
    else if (const auto* ch = document.getSession().findChannel (chainOwnerId))
    {
        return ch->name;
    }

    return {};
}

void MainComponent::askRemoveAux (const juce::Uuid& id)
{
    juce::Component::SafePointer<MainComponent> safeThis (this);
    juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                      .withIconType (juce::MessageBoxIconType::QuestionIcon)
                                      .withTitle (tr ("억스 채널 삭제"))
                                      .withMessage (tr ("이 억스 채널과 그 플러그인 설정이 지워집니다.\n삭제할까요?"))
                                      .withButton (tr ("삭제"))
                                      .withButton (tr ("취소")),
                                  [safeThis, id] (int result)
    {
        if (safeThis == nullptr || result != 1)
            return;

        safeThis->document.removeAux (id);   // the mics' sends to it go with it
    });
}

void MainComponent::revealCard (const juce::Component& card)
{
    const auto view = viewport.getViewArea();

    if (view.contains (card.getBounds()))
        return;

    const int bottom = juce::jmax (0, cardsHolder.getHeight() - view.getHeight());
    viewport.setViewPosition (0, juce::jlimit (0, bottom, juce::jmin (card.getY(), card.getBottom() + 12 - view.getHeight())));
}

void MainComponent::addPluginTo (PluginChain* chain, const juce::String& title, juce::Component* anchor)
{
    if (chain == nullptr)
        return;

    // where the button is now: opening the drawer narrows the cards and may move it (or hide it, in the FX drawer)
    const auto anchorArea = anchor != nullptr ? anchor->getScreenBounds() : juce::Rectangle<int>();
    openChainFor (chain, title);
    chainDrawer.showAddMenu (anchorArea.isEmpty() ? chainDrawer.getScreenBounds() : anchorArea);
}

void MainComponent::showPluginManager()
{
    if (pluginManagerWindow == nullptr)
    {
        pluginManagerWindow = std::make_unique<PluginManagerWindow> (engine.getPluginHost(), settings, PluginPreset::defaultFolder());
        // on this display, title bar and all (960 x 760 is taller than a 1366x768 or 1080p-at-150% screen's room)
        const auto around = getScreenBounds();
        const auto frame = pluginManagerWindow->getPeer() != nullptr ? pluginManagerWindow->getPeer()->getFrameSize() : juce::BorderSize<int> (31, 8, 8, 8);
        if (const auto* display = juce::Desktop::getInstance().getDisplays().getDisplayForRect (around))
            pluginManagerWindow->setBounds (placeWithFrame ({ pluginManagerWindow->getWidth(), pluginManagerWindow->getHeight() }, around.getCentre(),
                                                            display->userBounds.toNearestInt(), frame));
        else
            pluginManagerWindow->centreAroundComponent (this, pluginManagerWindow->getWidth(), pluginManagerWindow->getHeight());
        pluginManagerWindow->onVst2Changed = [this] (bool on)
        {
            // the switch changes what the menus offer and what a session opened from now on loads; the chains of
            // the session already open stay as they are until it is opened again - so say so, and offer to
            int vst2Slots = 0;
            const auto& session = document.getSession();
            auto count = [&vst2Slots] (const std::vector<PluginSlotState>& chain)
            {
                for (const auto& slot : chain)
                    if (slot.format == "VST")
                        ++vst2Slots;
            };

            for (const auto& c : session.channels)
                count (c.chain);

            for (const auto& a : session.auxes)
                count (a.chain);

            for (const auto& f : session.fx)
                count (f.chain);

            count (session.master.chain);

            if (vst2Slots == 0)
            {
                showStatus (on ? tr ("VST2 플러그인 사용: 켬 (이제 열거나 넣는 것부터)") : tr ("VST2 플러그인 사용: 끔 (이제 열거나 넣는 것부터)"));
                return;
            }

            const auto slots = juce::String (vst2Slots);

            if (! document.hasFile())
            {
                showStatus (on ? trf ("이 세션의 VST2 자리 {0}개는 세션을 저장한 뒤 다시 열면 채워집니다", slots)
                               : trf ("이 세션의 VST2 플러그인 {0}개는 세션을 저장한 뒤 다시 열어야 빠집니다", slots), true);
                return;
            }

            showStatus (on ? tr ("VST2 플러그인 사용: 켬") : tr ("VST2 플러그인 사용: 끔"));
            juce::Component::SafePointer<MainComponent> safeThis (this);
            juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                              .withIconType (juce::MessageBoxIconType::QuestionIcon)
                                              .withTitle (on ? tr ("VST2 자리 채우기") : tr ("VST2 플러그인 빼기"))
                                              .withMessage (on ? trf ("이 세션에 VST2 플러그인 자리가 {0}개 있습니다 (VST2가 꺼져 있어 비워 둔 자리).\n세션을 다시 열어 그 자리를 채울까요?", slots)
                                                               : trf ("이 세션의 VST2 플러그인 {0}개는 세션을 다시 열 때까지 그대로 동작합니다.\n지금 세션을 다시 열어 그 자리를 비울까요? (세션 파일은 그대로, 다시 켜면 돌아옵니다)", slots))
                                              .withButton (tr ("다시 열기"))
                                              .withButton (tr ("나중에")),
                                          [safeThis] (int result)
            {
                if (safeThis != nullptr && result == 1 && safeThis->document.hasFile())
                    safeThis->openSession (safeThis->document.getFile());
            });
        };
    }

    pluginManagerWindow->open();
}

void MainComponent::showPluginGroups (const juce::Uuid& channelId)
{
    if (pluginGroupsWindow == nullptr)
    {
        pluginGroupsWindow = std::make_unique<PluginGroupsWindow> (document);
        pluginGroupsWindow->centreAroundComponent (this, pluginGroupsWindow->getWidth(), pluginGroupsWindow->getHeight());   // on this display, inside it
    }

    pluginGroupsWindow->open (channelId);
}

void MainComponent::setCollabSession (collab::CollabSession* session)
{
    if (collabSession == session) return;
    collabWindow.reset();
    if (studioWindow) studioWindow->getController().setPartnerDirectory (nullptr);
    partnerDirectory.reset();
    collabSession = session;
    if (session) partnerDirectory = std::make_unique<collab::CollabPartnerDirectory> (*session);
    if (studioWindow) studioWindow->getController().setPartnerDirectory (partnerDirectory.get());
}

void MainComponent::showCollabWindow()
{
    if (collabSession == nullptr) return;
    if (collabWindow == nullptr)
    {
        collabWindow = std::make_unique<CollabWindow> (*collabSession, settings, [this]
        {
            const auto device = engine.getOpenDevice();
            CollabPanel::OutputPairs pairs;
            pairs.names = outputNames; pairs.asio = device.isAsio(); pairs.hasOutput = device.output.isNotEmpty();
            pairs.running = engine.isDeviceRunning(); pairs.numOutputs = engine.getNumDeviceOutputs();
            return pairs;
        });
        collabWindow->centreAroundComponent (this, collabWindow->getWidth(), collabWindow->getHeight());
    }
    collabWindow->open();
}

void MainComponent::showLoudnessWindow()
{
    if (loudnessWindow == nullptr)
    {
        loudnessWindow = std::make_unique<LoudnessWindow> (engine, settings);
        loudnessWindow->centreAroundComponent (this, loudnessWindow->getWidth(), loudnessWindow->getHeight());   // on this display, inside it
    }

    loudnessWindow->open();
}

void MainComponent::showRecordingWindow()
{
    if (recordingWindow == nullptr)
    {
        recordingWindow = std::make_unique<RecordingWindow> (engine, settings);
        recordingWindow->centreAroundComponent (this, recordingWindow->getWidth(), recordingWindow->getHeight());
    }
    recordingWindow->open();
}

//==============================================================================
static constexpr int maxDeviceChannelsShown = MixSession::maxDeviceChannels;

void MainComponent::updateDeviceNames()
{
    inputNames.clear();
    outputNames.clear();
    juce::StringArray names;
    const auto current = engine.getOpenDevice();
    auto typeName = current.type;
    const auto types = AudioBackends::availableTypes (engine.getDeviceManager());
    if (! types.contains (typeName) && ! types.isEmpty()) typeName = types[0];

    for (auto* type : engine.getDeviceManager().getAvailableDeviceTypes())
    {
        if (type->getTypeName() != typeName)
            continue;

        type->scanForDevices();
        names = type->getDeviceNames (! typeName.containsIgnoreCase ("ASIO"));
    }

    if (auto* device = engine.getDeviceManager().getCurrentAudioDevice())
    {
        inputNames = device->getInputChannelNames();
        outputNames = current.isAsio() ? device->getOutputChannelNames()
                                     : current.output.isEmpty() ? juce::StringArray() : juce::StringArray { "1", "2" };
        inputNames.removeRange (maxDeviceChannelsShown, inputNames.size());
        outputNames.removeRange (current.isAsio() ? maxDeviceChannelsShown : 2, outputNames.size());
    }

    topBar.setDevices (names, current.input, typeName);
}

void MainComponent::chooseDevice (const juce::String& name)
{
    auto wanted = engine.getOpenDevice();
    if (wanted.input == name && engine.isRunningWhole())   // with a part stopped it is reopened below
        return;
    if (wanted.input.isEmpty())
    {
        const auto types = AudioBackends::availableTypes (engine.getDeviceManager());
        if (! types.contains (wanted.type) && ! types.isEmpty()) wanted.type = types[0];
        wanted.bufferSize = 0;
        wanted.sampleRate = wanted.isAsio() ? 0.0 : 48000.0;
    }
    wanted.input = name;
    if (wanted.isAsio()) wanted.output = name;
    const auto error = engine.openDevice (wanted);

    if (error.isNotEmpty())
    {
        showStatus (error, true);
        updateDeviceNames();
        return;
    }

    deviceChosen();
}

void MainComponent::reopenIfStopped (const juce::String& name)
{
    // the device that runs, picked again: reopened as it is when part of it stopped (the status line's advice). One no
    // longer open is not reopened from a list that showed it before: the bar lists what there is to pick afresh.
    const auto current = engine.getOpenDevice();
    if (current.input != name || engine.isRunningWhole())
        return;

    const auto error = engine.openDevice (current);

    if (error.isNotEmpty())
    {
        showStatus (error, true);
        updateDeviceNames();
        return;
    }

    deviceChosen();
}

void MainComponent::deviceChanged()
{
    // any change of the device manager (a pick, a fallback, a hot-plug): names, pickers, the saved state - not the
    // session, which keeps asking for the device it was saved with until the operator picks another one
    if (engine.isDeviceRunning()) settings.setLastDevice (engine.getOpenDevice());
    updateDeviceNames();
    rebuildCards();
}

void MainComponent::deviceChosen()
{
    deviceChanged();

    if (startupNote.isNotEmpty() && ! startupNoteIsSafeMode && engine.isDeviceRunning())
        setStartupNote ({}, false, false);   // the startup device error is over: a device runs

    if (engine.isDeviceRunning())
        document.setDeviceInfo (engine.getOpenDevice());
}

//==============================================================================
void MainComponent::timerCallback()
{
    masterCard.setRecordingSnapshot (engine.getRecorder().snapshot());
    const auto peerMeter = engine.getCollab().readRemoteMeter();
    if (collabWindow != nullptr) collabWindow->pushMeter (peerMeter);
    engine.getLoudnessMeter().poll();   // the LUFS numbers keep up whether or not their window is open (an hour-long stream reads whole)
    const auto inView = viewport.getViewArea();   // a tall window scrolls: every meter is read and advances, only the cards on screen repaint

    for (auto& card : cards)
        card->pushMeter (engine.readChannelMeter (card->getChannelId()), card->getBounds().intersects (inView));

    for (auto& card : auxCards)
        card->pushMeter (engine.readAuxMeter (card->getAuxId()), card->getBounds().intersects (inView));

    for (const auto& f : document.getSession().fx)
        fxDrawer.pushMeter (f.id, engine.readFxMeter (f.id));

    masterCard.pushMeter (engine.readMasterMeter());

    if (topBar.devicesWaiting())   // the devices changed in the middle of a pick from the bar's list
        updateDeviceNames();

    const bool running = engine.isDeviceRunning();
    topBar.setStatus (engine.getSampleRate(), engine.getBlockSize(), engine.getLatencyMs(), engine.getDspLoad(), running, engine.getDeviceFormat());
    masterCard.setLatency (running ? engine.getLatencyMs() : 0.0, running ? engine.getBlockSize() : 0, engine.getSampleRate());

    const double now = juce::Time::getMillisecondCounterHiRes();

    finishObsPluginCheck();
    if (now >= nextObsPollMs)
    {
        nextObsPollMs = now + 500.0;
        refreshObsStatus();
    }

    if (running && engine.isSplitMonitor() && ! engine.isMonitorRunning())
    {
        statusLeft.setColour (juce::Label::textColourId, Palette::danger);
        statusLeft.setText (tr ("모니터 출력 멈춤 - 설정에서 출력 장치를 확인하세요"), juce::dontSendNotification);
    }
    else if (now < statusUntilMs)
    {
        statusLeft.setText (statusText, juce::dontSendNotification);
    }
    else
    {
        statusLeft.setColour (juce::Label::textColourId, Palette::dimText);   // an error's red goes with its text
        statusLeft.setText (trf ("{0}   끊김 {1}회", (running ? tr ("오디오 동작 중") : tr ("오디오 멈춤 - 설정에서 오디오 장치를 확인하세요")), juce::String (engine.getXRunCount())),
                            juce::dontSendNotification);
    }

    document.pollPluginEdits();   // a knob turned in a plugin editor: the title shows the session as changed

    // a plugin that faulted (threw, or produced NaN / Inf): dry from then on, and the operator is told once
    juce::StringArray faulted, stalled;
    engine.forEachChain ([&] (PluginChain& chain) { faulted.addArray (chain.takeNewFaults()); stalled.addArray (chain.takeNewStalls()); });
    bool noteChanged = false;

    for (const auto& name : faulted)
        if (! faultedPlugins.contains (name))
        {
            faultedPlugins.add (name);
            noteChanged = true;
        }

    for (const auto& name : stalled)
        if (! stalledPlugins.contains (name))
        {
            stalledPlugins.add (name);
            noteChanged = true;
        }

    if (noteChanged)
    {
        // every plugin told of so far stays in the line (a later fault must not push an earlier one out)
        pluginNote.clear();

        if (! faultedPlugins.isEmpty())
            pluginNote << trf ("플러그인 오류로 꺼짐: {0} - 그 자리는 소리를 그대로 통과시킵니다. 체인에서 빼거나 다시 넣으세요.", faultedPlugins.joinIntoString (", "));

        if (! stalledPlugins.isEmpty())
            pluginNote << (pluginNote.isEmpty() ? "" : "\n") << trf ("응답이 없어 건너뛰는 중: {0} - 그 플러그인이 다시 답하면 소리가 돌아옵니다.", stalledPlugins.joinIntoString (", "));

        refreshNotice();
    }

    // a plugin with latency inside a mic chain: its pre-fader send and its direct output no longer line up with the
    // master (checked once a second; the line comes and goes with the chains)
    if (--ticksUntilLatencyCheck <= 0)
    {
        ticksUntilLatencyCheck = 30;
        int worst = 0;

        for (const auto& c : document.getSession().channels)
            if (auto* chain = engine.getChannelChain (c.id))
                worst = juce::jmax (worst, chain->getLatencySamples());

        const auto sr = juce::jmax (1.0, engine.getSampleRate());
        const juce::String text = worst > 0 && ! settings.getLatencyNoticeDismissed()
                                      ? trf ("마이크 체인에 지연이 있는 플러그인이 있습니다 ({0} ms). 프리 센드나 직접 출력을 마스터와 같이 쓰면 위상이 어긋날 수 있습니다.", juce::String (1000.0 * worst / sr, 1))
                                      : juce::String();

        if (text != latencyNote)
        {
            latencyNote = text;
            refreshNotice();
        }
    }

    openPendingCommandLineFiles();
}

bool MainComponent::saveIfDirty()
{
    std::optional<MixSession> captured;
    document.checkPluginStates (&captured);
    if (! document.isDirty() || ! document.hasFile())
        return true;   // nothing to write

    const auto result = document.saveIfPossible (captured ? &*captured : nullptr);

    if (result.failed())
    {
        showStatus (trf ("저장 실패: {0}", result.getErrorMessage()), true);
        setSaveError (trf ("저장 실패: {0}", result.getErrorMessage()));
        return false;
    }

    setSaveError ({});
    topBar.refresh();
    return true;
}

void MainComponent::setSessionNote (const juce::String& text, bool error)
{
    sessionNote = text;
    sessionNoteIsError = error;
    refreshNotice();
}

void MainComponent::setStartupNote (const juce::String& text, bool error, bool safeModeNote)
{
    startupNote = text;
    startupNoteIsError = error;
    startupNoteIsSafeMode = safeModeNote;
    refreshNotice();
}

void MainComponent::setSaveError (const juce::String& message)
{
    if (saveErrorNote == message)
        return;

    saveErrorNote = message;
    refreshNotice();
}

void MainComponent::refreshNotice()
{
    juce::StringArray lines;

    if (sessionNote.isNotEmpty())
        lines.add (sessionNote);

    if (startupNote.isNotEmpty())
        lines.add (startupNote);

    if (pluginNote.isNotEmpty())
        lines.add (pluginNote);

    if (latencyNote.isNotEmpty())
        lines.add (latencyNote);

    if (saveErrorNote.isNotEmpty())
        lines.add (saveErrorNote);

    if (hotkeyErrorNote.isNotEmpty())
        lines.add (hotkeyErrorNote);

    if (obsInstallNote.isNotEmpty())
        lines.add (obsInstallNote);

    noticeVisible = ! lines.isEmpty();
    noticeIsError = (sessionNote.isNotEmpty() && sessionNoteIsError)
                    || (startupNote.isNotEmpty() && startupNoteIsError)
                    || pluginNote.isNotEmpty()
                    || saveErrorNote.isNotEmpty()
                    || hotkeyErrorNote.isNotEmpty()
                    || (obsInstallNote.isNotEmpty() && obsInstallError);
    noticeText.setText (lines.joinIntoString ("\n"), false);
    resized();
    repaint();
}

static void commitPendingRename()
{
    // a name still being typed in a card (a Label's editor) goes into the document before the session is saved
    // or replaced - the editor commits on its own only when it loses the focus, and that arrives later
    if (auto* focused = juce::Component::getCurrentlyFocusedComponent())
        if (auto* label = dynamic_cast<juce::Label*> (focused->getParentComponent()))
            if (label->isBeingEdited())
                label->hideEditor (false);
}

bool MainComponent::keyPressed (const juce::KeyPress& key, juce::Component*)
{
    if (key == juce::KeyPress (juce::KeyPress::escapeKey) && drawer != Drawer::none)
    {
        showDrawer (Drawer::none);   // Esc closes the chain / FX drawer (in a narrow window it covers everything)
        return true;
    }

    // the session shortcuts, wherever the focus is in the window (a text field lets them through)
    const auto mods = key.getModifiers();

    if (! mods.isCtrlDown() || mods.isAltDown())
        return false;

    const auto code = key.getKeyCode();

    if (code == 'S' || code == 's')
    {
        commitPendingRename();

        if (mods.isShiftDown())
            saveSessionAs();
        else
            saveSession();

        return true;
    }

    if ((code == 'N' || code == 'n') && ! mods.isShiftDown())
    {
        commitPendingRename();
        newSession();
        return true;
    }

    return false;
}

void MainComponent::parentHierarchyChanged()
{
    // the grip resizes the window itself; the window's constrainer keeps the minimum size (MainWindow sets its limits
    // before the content goes in)
    if (cornerGrip == nullptr)
    {
        if (auto* window = findParentComponentOfClass<juce::ResizableWindow>())
        {
            cornerGrip = std::make_unique<juce::ResizableCornerComponent> (window, window->getConstrainer());
            cornerGrip->setAlwaysOnTop (true);
            addAndMakeVisible (*cornerGrip);
            resized();
        }
    }
}

void MainComponent::hideNotice()
{
    // the latency line is the one that would come straight back (it is worked out again every second): closing it
    // is the operator saying they know, so it stays closed - for good, in this Windows user's settings. (The master
    // card's 지연 is the device's, not the plugins': dismissing this hides the only reading of the chains'.)
    if (latencyNote.isNotEmpty())
        settings.setLatencyNoticeDismissed (true);

    // the close button: every line goes
    sessionNote.clear();
    startupNote.clear();
    pluginNote.clear();
    latencyNote.clear();
    saveErrorNote.clear();
    hotkeyErrorNote.clear();
    obsInstallNote.clear();
    refreshNotice();
}

void MainComponent::showStatus (const juce::String& text, bool error)
{
    statusText = text;
    statusUntilMs = juce::Time::getMillisecondCounterHiRes() + (error ? 8000.0 : 4000.0);
    statusLeft.setColour (juce::Label::textColourId, error ? Palette::danger : Palette::dimText);
    statusLeft.setText (text, juce::dontSendNotification);
}

//==============================================================================
juce::File MainComponent::defaultSessionFolder() const
{
    auto folder = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("LiveMix");
    folder.createDirectory();
    return folder;
}

void MainComponent::askSaveBeforeUpdate (std::function<void (bool)> reply)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (updateSavePending)
    {
        if (updateSaveDialog != nullptr)
            updateSaveDialog->toFront (true);
        reply (false);
        return;
    }

    discardForUpdate = false;
    discardRecordingForUpdate = false;
    if (isUploadingBackup())
    {
        reply (false);
        return;
    }

    // once this session lets the update go on, the recording session is asked about (over its window)
    juce::Component::SafePointer<MainComponent> self (this);
    reply = [self, next = std::move (reply)] (bool proceed)
    {
        if (self == nullptr || ! proceed)
        {
            next (false);
            return;
        }
        self->askSaveRecordingBeforeUpdate ([self, next] (bool go)
        {
            if (! go && self != nullptr)
                self->discardForUpdate = false;   // the update does not go on: LiveMix's 아니오 is taken back with it
            next (go);
        });
    };

    document.pollPluginEdits();
    document.checkPluginStates();
    if (! document.isDirty())
    {
        reply (true);
        return;
    }

    // The session may be hidden in the tray or minimised when WinSparkle asks.
    if (auto* window = dynamic_cast<juce::ResizableWindow*> (getTopLevelComponent()))
    {
        window->setVisible (true);
        window->setMinimised (false);
        window->toFront (true);
    }

    const auto message = document.hasFile()
        ? trf ("\"{0}\"에 저장하지 않은 변경이 있습니다. 저장하시겠습니까?", document.getDisplayName())
        : tr ("이 세션은 아직 파일로 저장되지 않았습니다. 저장하시겠습니까?");
    auto* alert = new juce::AlertWindow (tr ("업데이트 설치"), message,
        juce::MessageBoxIconType::QuestionIcon, this);
    alert->addButton (tr ("예"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    alert->addButton (tr ("아니오"), 2);
    alert->setVisible (true);
    updateSaveDialog = alert;
    updateSavePending = true;

    juce::Component::SafePointer<MainComponent> safeThis (this);
    auto finish = [safeThis, reply = std::move (reply)] (bool proceed)
    {
        if (safeThis != nullptr)
            safeThis->updateSavePending = false;
        reply (safeThis != nullptr && proceed);
    };
    alert->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, finish] (int result)
    {
        if (safeThis == nullptr)
        {
            finish (false);
            return;
        }

        safeThis->updateSaveDialog = nullptr;
        if (result != 1)
        {
            safeThis->discardForUpdate = result == 2;
            finish (result == 2);
            return;
        }

        if (! safeThis->document.hasFile())
        {
            safeThis->saveSessionAs (finish);
            return;
        }

        const auto saved = safeThis->document.saveIfPossible();
        if (saved.wasOk())
        {
            safeThis->setSaveError ({});
            safeThis->topBar.refresh();
        }
        else
            safeThis->setSaveError (saved.getErrorMessage());
        finish (saved.wasOk());
    }), true);
    alert->toFront (true);
}

void MainComponent::applyUpdateDecisionBeforeQuit()
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    // A failed installer launch must leave the ordinary save/quit path intact.
    if (std::exchange (discardForUpdate, false))
        document.discardUnsavedChanges();
    if (std::exchange (discardRecordingForUpdate, false) && studioWindow != nullptr)
        studioWindow->discardChanges();
}

void MainComponent::askSaveRecordingBeforeUpdate (std::function<void (bool)> reply)
{
    if (studioWindow == nullptr)
    {
        reply (true);
        return;
    }

    auto& studio = studioWindow->getController();
    studio.stop();   // a take running becomes a region before anything is asked
    if (! studio.isDirty())
    {
        reply (true);
        return;
    }

    studioWindow->open (this);   // the question shows over the recording window, as LiveMix's over its own
    // one sentence a line, as the recording window's own question: the box would break a word in two
    const auto message = studio.hasFile()
        ? trf ("레코딩 세션 \"{0}\"에 저장하지 않은 변경이 있습니다.\n저장하시겠습니까?", studio.getDisplayName())
        : tr ("이 레코딩 세션은 아직 파일로 저장되지 않았습니다.\n저장하시겠습니까?");
    auto* alert = new juce::AlertWindow (tr ("업데이트 설치"), message,
        juce::MessageBoxIconType::QuestionIcon, studioWindow.get());
    alert->addButton (tr ("예"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    alert->addButton (tr ("아니오"), 2);
    alert->setVisible (true);
    updateSaveDialog = alert;
    updateSavePending = true;

    juce::Component::SafePointer<MainComponent> safeThis (this);
    auto finish = [safeThis, done = std::move (reply)] (bool proceed)
    {
        if (safeThis != nullptr)
            safeThis->updateSavePending = false;
        done (safeThis != nullptr && proceed);
    };
    alert->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, finish] (int result)
    {
        if (safeThis == nullptr || safeThis->studioWindow == nullptr)
        {
            finish (false);
            return;
        }

        safeThis->updateSaveDialog = nullptr;
        if (result != 1)
        {
            safeThis->discardRecordingForUpdate = result == 2;   // dropped only when the installer asks to quit
            finish (result == 2);
            return;
        }

        safeThis->studioWindow->saveSession (finish);   // never saved: the save dialog; a failure shows in its window
    }), true);
    alert->toFront (true);
}

void MainComponent::secureBeforeQuit (std::function<void()> action)
{
    if (studioWindow != nullptr) studioWindow->getController().cancelImport();
    juce::Component::SafePointer<MainComponent> safeThis (this);
    withSessionSecured ([safeThis, action]
    {
        if (safeThis == nullptr)
            return;
        if (safeThis->studioWindow == nullptr)
        {
            action();
            return;
        }
        safeThis->studioWindow->secureSession ([action] (bool proceed)
        {
            if (proceed)
                action();
        });
    });
}

void MainComponent::saveRecordingIfDirty()
{
    if (studioWindow == nullptr)
        return;
    auto& studio = studioWindow->getController();
    studio.cancelImport();
    studio.stop();
    if (studio.isDirty() && studio.hasFile())
        studio.save();   // shutting down: a failure has nowhere left to show
}

studio::StudioWindow& MainComponent::getStudioWindow()
{
    if (studioWindow == nullptr)
    {
        studioWindow = std::make_unique<studio::StudioWindow> (document, settings);
        studioWindow->getController().setPartnerDirectory (partnerDirectory.get());
        studioWindow->onNoticeAfterClose = [this] (const juce::String& text) { showStatus (text, true); };
    }
    return *studioWindow;
}

void MainComponent::showStudioWindow()
{
    auto& window = getStudioWindow();
    // gom 12/10: 새로 만들기 or 불러오기 first, in a menu under [레코딩] ("C로가자"), every time - also with the window
    // open (another session); a take being recorded only brings the window to the front
    if (window.isVisible() && window.getController().isRecording())
    {
        window.open (this);
        return;
    }
    studioMenuItem.setMenuOpen (true);
    juce::Component::SafePointer<MainComponent> safe (this);
    window.showSessionMenu (studioMenuItem, this, [safe] { if (safe != nullptr) safe->studioMenuItem.setMenuOpen (false); });
}

void MainComponent::withSessionSecured (std::function<void()> action)
{
    document.pollPluginEdits();   // a knob turned since the last timer tick counts
    std::optional<MixSession> captured;
    document.checkPluginStates (&captured);

    if (! document.isDirty())
    {
        action();
        return;
    }

    juce::Component::SafePointer<MainComponent> safeThis (this);

    if (document.hasFile())
    {
        const auto result = document.saveIfPossible (captured ? &*captured : nullptr);

        if (result.wasOk())
        {
            setSaveError ({});
            topBar.refresh();
            action();
            return;
        }

        auto* alert = new juce::AlertWindow (tr ("저장 실패"),
                                             trf ("세션을 저장하지 못했습니다:\n{0}\n\n저장하지 않은 변경을 버리고 계속할까요?", result.getErrorMessage()),
                                             juce::MessageBoxIconType::WarningIcon, this);
        alert->addButton (tr ("버리고 계속"), 1);
        alert->addButton (tr ("취소"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
        alert->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, action] (int r)
        {
            if (safeThis != nullptr && r == 1)
            {
                safeThis->document.discardUnsavedChanges();   // the shutdown save must not resurrect what was just discarded
                action();
            }
        }), true);
        return;
    }

    auto* alert = new juce::AlertWindow (tr ("저장하지 않은 세션"), tr ("이 세션은 아직 파일로 저장되지 않았습니다. 저장할까요?"),
                                         juce::MessageBoxIconType::QuestionIcon, this);
    alert->addButton (tr ("저장"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    alert->addButton (tr ("저장 안 함"), 2);
    alert->addButton (tr ("취소"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
    alert->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, action] (int r)
    {
        if (safeThis == nullptr || r == 0)
            return;

        if (r == 2)
        {
            action();
            return;
        }

        safeThis->saveSessionAs ([safeThis, action] (bool saved)
        {
            if (safeThis != nullptr && saved)
                action();
        });
    }), true);
}

void MainComponent::newSession()
{
    withSessionSecured ([this]
    {
        const HotkeysHeld held (*this);
        document.newSession();
        faultedPlugins.clear();
        stalledPlugins.clear();
        pluginNote.clear();
        setSessionNote ({}, false);   // the old session's notes do not describe the new one
        setSaveError ({});
        showStatus (tr ("새 세션"));
    });
}

void MainComponent::openSession (const juce::File& file)
{
    withSessionSecured ([this, file] { loadSession (file); });
}

void MainComponent::loadSession (const juce::File& file)
{
    juce::StringArray warnings, pluginErrors;
    const HotkeysHeld held (*this);   // the plugins come back inside load(): no keypress may edit the session meanwhile
    const auto result = document.load (file, &warnings, &pluginErrors);

    if (result.failed())
    {
        setSessionNote (trf ("세션 열기 실패: {0}", result.getErrorMessage()), true);
        return;
    }

    faultedPlugins.clear();
    stalledPlugins.clear();
    pluginNote.clear();
    setSessionNote ({}, false);   // the previous session's notes; the startup note stays until a device runs
    setSaveError ({});
    settings.setLastSessionFile (file);
    settings.addRecentSession (file);
    showStatus (trf ("열림: {0}", file.getFileName()));

    if (safeMode)
    {
        if (! pluginErrors.isEmpty())   // the parser's own warnings (skipped entries) stay: they are data the operator must know about
            warnings.add (tr ("안전 모드: 플러그인과 세션의 장치를 불러오지 않았습니다 (설정은 세션에 그대로 남습니다)"));
    }
    else
    {
        warnings.addArray (pluginErrors);

        // the device the session was saved with: a show saved for interface B must not run on A without a word
        const auto deviceWarning = engine.openSessionDevice (document.getSession().device);

        if (deviceWarning.isNotEmpty())
        {
            warnings.insert (0, deviceWarning);
            deviceChanged();
        }
        else
        {
            deviceChosen();   // the buffer / rate the device really runs at
        }
    }

    if (! warnings.isEmpty())
        setSessionNote (trf ("세션을 열었지만 확인이 필요합니다: {0}", warnings.joinIntoString ("\n")), true);
}

void MainComponent::openSessionDialog()
{
    chooser = std::make_unique<juce::FileChooser> (tr ("세션 열기"), document.hasFile() ? document.getFile().getParentDirectory() : defaultSessionFolder(), "*.livemix");
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this] (const juce::FileChooser& fc)
    {
        const auto file = fc.getResult();

        if (file.existsAsFile())
            openSession (file);
    });
}

bool MainComponent::saveSession()
{
    if (! document.hasFile())
    {
        saveSessionAs();
        return false;
    }

    const auto result = document.saveIfPossible();

    if (result.failed())
    {
        setSaveError (trf ("저장 실패: {0}", result.getErrorMessage()));
        return false;
    }

    setSaveError ({});
    settings.setLastSessionFile (document.getFile());
    settings.addRecentSession (document.getFile());
    showStatus (trf ("저장됨: {0}", document.getFile().getFileName()));
    return true;
}

void MainComponent::saveSessionAs (std::function<void (bool)> then)
{
    const auto suggested = (document.hasFile() ? document.getFile().getParentDirectory() : defaultSessionFolder())
                               .getChildFile (document.getDisplayName() + MixSession::fileExtension);
    chooser = std::make_unique<juce::FileChooser> (tr ("세션 저장"), suggested, "*.livemix");
    juce::Component::SafePointer<MainComponent> safeThis (this);
    chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
                          [safeThis, then] (const juce::FileChooser& fc)
    {
        if (safeThis == nullptr)
            return;

        auto& self = *safeThis;
        auto file = fc.getResult();

        if (file == juce::File())
        {
            if (then)
                then (false);

            return;
        }

        if (! file.hasFileExtension (MixSession::fileExtension))
        {
            file = file.withFileExtension (MixSession::fileExtension);

            // the chooser warned about the name the operator typed (e.g. "Show.txt"), not this one: never overwrite it unseen
            if (file.existsAsFile())
            {
                self.setSaveError (trf ("같은 이름의 세션 파일이 이미 있습니다 (확장자를 붙인 이름): {0}", file.getFullPathName()));

                if (then)
                    then (false);

                return;
            }
        }

        // the document takes the new file's name unless the operator gave the session one of its own
        const auto result = self.document.save (file);

        if (result.failed())
        {
            self.setSaveError (trf ("저장 실패: {0}", result.getErrorMessage()));

            if (then)
                then (false);

            return;
        }

        self.setSaveError ({});
        self.settings.setLastSessionFile (file);
        self.settings.addRecentSession (file);
        self.showStatus (trf ("저장됨: {0}", file.getFileName()));

        if (then)
            then (true);
    });
}

bool MainComponent::openFromCommandLine (const juce::String& commandLine)
{
    const juce::ArgumentList args ("LiveMix", commandLine);
    bool mixNamed = false, recordingNamed = false;
    for (const auto& arg : args.arguments)
    {
        const auto file = arg.resolveAsFile();
        if (! mixNamed && file.hasFileExtension (MixSession::fileExtension))
        {
            pendingCommandLineFile = file;
            mixNamed = true;   // even a missing mix keeps its notice instead of silently restoring the last one
        }
        else if (! recordingNamed && file.hasFileExtension (studio::Session::fileExtension))
        {
            pendingRecordingFile = file;
            recordingNamed = true;
        }
    }

    openPendingCommandLineFiles();
    return mixNamed;
}

void MainComponent::openPendingCommandLineFiles()
{
    if (pendingCommandLineFile != juce::File() && juce::Component::getCurrentlyModalComponent() == nullptr)
        openSession (std::exchange (pendingCommandLineFile, {}));

    // On startup the recording tracks need the restored (or default) mix. The timer also retries after a save question.
    if (pendingRecordingFile != juce::File() && document.hasAppliedGraph()
        && juce::Component::getCurrentlyModalComponent() == nullptr)
        getStudioWindow().openFromCommandLine (std::exchange (pendingRecordingFile, {}), this);
}

juce::StringArray MainComponent::getMenuBarNames()
{
    return { tr ("세션"), tr ("온라인 백업"), tr ("설정"), tr ("합방"), tr ("도움말") };
}

juce::PopupMenu MainComponent::getMenuForIndex (int topLevelMenuIndex, const juce::String&)
{
    juce::PopupMenu menu;
    auto withShortcut = [] (int id, const juce::String& text, const juce::String& shortcut)
    {
        juce::PopupMenu::Item item (text);
        item.itemID = id;
        item.shortcutKeyDescription = shortcut;
        return item;
    };

    switch (topLevelMenuIndex)
    {
        case 0:
        {
            menu.addItem (withShortcut (1, tr ("새 세션"), "Ctrl+N"));
            menu.addItem (2, tr ("열기..."));
            menu.addItem (withShortcut (3, tr ("저장"), "Ctrl+S"));
            menu.addItem (withShortcut (4, tr ("다른 이름으로 저장..."), "Ctrl+Shift+S"));
            menu.addSeparator();
            menu.addItem (5, tr ("세션 이름 바꾸기..."));

            const auto recent = settings.getRecentSessions();

            if (! recent.isEmpty())
            {
                juce::PopupMenu recentMenu;

                for (int i = 0; i < recent.size(); ++i)
                    recentMenu.addItem (100 + i, juce::File (recent[i]).getFileNameWithoutExtension());

                menu.addSeparator();
                menu.addSubMenu (tr ("최근 세션"), recentMenu);
            }

            menu.addSeparator();
            menu.addItem (9, tr ("종료"));
            break;
        }

        case 1:
            menu.addItem (1, tr ("온라인 백업 창 열기..."));
            break;

        case 2:
            menu.addItem (1, tr ("설정..."));
            menu.addItem (2, tr ("플러그인 관리..."));
            menu.addItem (3, tr ("LUFS 미터..."));
            break;

        case 3:
            menu.addItem (1, tr ("합방 창 열기..."), collabSession != nullptr);
            break;

        case 4:
            menu.addItem (1, tr ("커뮤니티 (카카오톡 오픈채팅)"));
            menu.addItem (2, tr ("업데이트 확인..."), Updater::isAvailable());
            menu.addSeparator();
            menu.addItem (3, tr ("LiveMix 정보"));
            break;

        default:
            break;
    }

    return menu;
}

void MainComponent::menuItemSelected (int id, int topLevelMenuIndex)
{
    switch (topLevelMenuIndex)
    {
        case 0:
            switch (id)
            {
                case 1: newSession(); break;
                case 2: openSessionDialog(); break;
                case 3: saveSession(); break;
                case 4: saveSessionAs(); break;
                case 5: renameSessionDialog(); break;
                case 9:
                    if (auto* app = juce::JUCEApplication::getInstance())
                        app->systemRequestedQuit();
                    break;
                default:
                    if (id >= 100)
                    {
                        const auto recent = settings.getRecentSessions();

                        if (id - 100 < recent.size())
                            openSession (juce::File (recent[id - 100]));
                    }
                    break;
            }
            break;

        case 1:
            if (id == 1)
                showBackupDialog();
            break;

        case 2:
            if (id == 1)
                showSettingsDialog();
            else if (id == 2)
                showPluginManager();
            else if (id == 3)
                showLoudnessWindow();
            break;

        case 3:
            if (id == 1)
                showCollabWindow();
            break;

        case 4:
            if (id == 1)
                juce::URL (Links::feedbackChat).launchInDefaultBrowser();
            else if (id == 2)
                Updater::checkForUpdatesWithUI();
            else if (id == 3)
                showAbout();
            break;

        default:
            break;
    }
}

void MainComponent::renameSessionDialog()
{
    auto* alert = new juce::AlertWindow (tr ("세션 이름"), tr ("이 세션의 이름 (창 제목과 위쪽 이름 칸에 씁니다). 비우면 세션 파일의 이름을 씁니다."), juce::MessageBoxIconType::NoIcon);
    const auto shown = document.getDisplayName();
    alert->addTextEditor ("name", shown, tr ("이름"));
    alert->addButton (tr ("확인"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    alert->addButton (tr ("취소"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
    juce::Component::SafePointer<MainComponent> safeThis (this);
    alert->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, alert, shown] (int r)
    {
        if (safeThis == nullptr || r != 1)
            return;

        // 확인 on the name already shown is not a choice: storing it would tie a session with no name of its own to
        // the file it happens to be in, and the next "다른 이름으로 저장" would go on showing the old name
        if (alert->getTextEditorContents ("name").trim() != shown.trim())
            safeThis->document.setSessionName (alert->getTextEditorContents ("name"));
    }), true);
    focusAlertTextEditor (*alert, "name");
}

void MainComponent::showAbout()
{
    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::InfoIcon, "LiveMix " + juce::JUCEApplication::getInstance()->getApplicationVersion(),
                                            tr ("방송용 라이브 마이크 VST3 · VST2 호스트\n곰튀김\n\nVST is a trademark of Steinberg Media Technologies GmbH."), tr ("확인"));
}

void MainComponent::showBackupDialog()
{
    juce::Component::SafePointer<MainComponent> safeThis (this);
    BackupDialog::Callbacks callbacks;
    callbacks.presetRestored = [safeThis]
    {
        if (safeThis != nullptr && safeThis->pluginManagerWindow != nullptr)
            safeThis->pluginManagerWindow->refreshPresets();
    };
    callbacks.status = [safeThis] (const juce::String& message, bool error)
    {
        if (safeThis != nullptr)
            safeThis->showStatus (message, error);
    };
    callbacks.saveBeforeUpload = [safeThis]() -> bool
    {
        if (safeThis == nullptr)
            return false;

        auto& self = *safeThis;

        if (! self.document.hasFile())
        {
            self.showStatus (tr ("먼저 세션을 저장하세요 (세션 > 저장)"), true);
            return false;
        }

        self.document.pollPluginEdits();

        if (! self.saveIfDirty())
        {
            self.showStatus (tr ("세션을 저장하지 못해 백업을 시작하지 않았습니다"), true);   // an upload of the stale file would pass for a backup
            return false;
        }

        return true;
    };
    callbacks.restore = [safeThis] (const juce::File& file)
    {
        if (safeThis != nullptr)
            safeThis->openSession (file);
    };
    BackupDialog::show (document, settings, backup, this, std::move (callbacks));
}

void MainComponent::setHotkey (juce::StringArray& failures, int id, const juce::String& description, const juce::String& what)
{
    if (description.isEmpty())
    {
        hotkeys.clear (id);
        return;
    }

    juce::String error;

    if (! hotkeys.set (id, juce::KeyPress::createFromDescription (description), error))
        failures.add (trf ("{0} 핫키({1}) 등록 실패: {2}", what, description, error));
}

void MainComponent::registerHotkeys()
{
    fixedKeyFailures.clear();
    setHotkey (fixedKeyFailures, 1, settings.getMicMuteHotkey(), tr ("마이크 뮤트그룹"));
    setHotkey (fixedKeyFailures, 2, settings.getFxMuteHotkey(), tr ("FX 뮤트그룹"));
    setHotkey (fixedKeyFailures, 3, settings.getWindowHotkey(), tr ("창 숨기기/불러오기"));
    setHotkey (fixedKeyFailures, allMicsHotkeyId, settings.getMicAllMuteHotkey(), tr ("마이크 전체 뮤트"));
    setHotkey (fixedKeyFailures, allFxHotkeyId, settings.getFxAllMuteHotkey(), tr ("FX 전체 뮤트"));

    for (int group = 1; group <= MixSession::maxPluginGroups; ++group)
    {
        setHotkey (fixedKeyFailures, firstPluginGroupHotkeyId + group - 1, settings.getPluginGroupHotkey (group),
                   trf ("플러그인 그룹 {0}", juce::String (group)));
        setHotkey (fixedKeyFailures, firstMasterPluginGroupHotkeyId + group - 1, settings.getMasterPluginGroupHotkey (group),
                   trf ("마스터 플러그인 그룹 {0}", juce::String (group)));
        setHotkey (fixedKeyFailures, firstPluginGroupWindowHotkeyId + group - 1, settings.getPluginGroupWindowHotkey (group),
                   trf ("플러그인 그룹 {0} 화면", juce::String (group)));
    }

    trackKeyFailures = applyTrackHotkeys();
    showHotkeyFailures();
}

void MainComponent::registerTrackHotkeys()
{
    auto failures = applyTrackHotkeys();

    if (failures == trackKeyFailures)
        return;   // nothing new: a refusal the operator closed stays closed across session opens (audit LB-1)

    trackKeyFailures = std::move (failures);
    showHotkeyFailures();
}

juce::StringArray MainComponent::applyTrackHotkeys()
{
    // a mic / FX number the session has no track for is left unregistered: the other programs keep that key
    juce::StringArray failures;

    for (const auto& track : TrackHotkeys::registrations (document.getSession(), settings))
        setHotkey (failures, track.id, track.key, track.what);

    registeredTrackCounts = trackCounts();
    return failures;
}

void MainComponent::showHotkeyFailures()
{
    auto failures = fixedKeyFailures;
    failures.addArray (trackKeyFailures);
    hotkeyErrorNote = failures.joinIntoString (" / ");
    if (hotkeyErrorNote.isNotEmpty())
        hotkeyErrorNote += tr (" 설정에서 다른 키로 바꿔 주세요.");
    refreshNotice();
}

void MainComponent::togglePluginGroupEverywhere (int group)
{
    bool switchedOff = false;
    const int channels = document.toggleGroupOnEveryChannel (group, switchedOff);

    if (channels == 0)
    {
        showStatus (trf ("플러그인 그룹 {0}이(가) 있는 마이크가 없습니다 (체인 열기 아래 '플러그인 그룹'에서 만듭니다)", juce::String (group + 1)), true);
        return;
    }

    showStatus (trf ("플러그인 그룹 {0}{1}  (마이크 {2}개)", juce::String (group + 1), (switchedOff ? tr (" 끔") : tr (" 켬")), juce::String (channels)));
}

void MainComponent::toggleMasterPluginGroup (int group)
{
    const auto& groups = document.getSession().master.pluginGroups;
    if (group < 0 || group >= (int) groups.size())
    {
        showStatus (trf ("마스터에 플러그인 그룹 {0}이(가) 없습니다 (마스터 카드의 '플러그인 그룹'에서 만듭니다)", group + 1), true);
        return;
    }
    const bool off = ! groups[(size_t) group].off;
    document.setMasterPluginGroupOff (group, off);
    showStatus (trf ("마스터 플러그인 그룹 {0}{1}", group + 1, off ? tr (" 끔") : tr (" 켬")));
}

void MainComponent::sendPluginWindowMouseInput()
{
   #if JUCE_WINDOWS
    // No movement, buttons or keys: TCP commands have no foreground grant from a hotkey.
    INPUT input {};
    input.type = INPUT_MOUSE;
    SendInput (1, &input, sizeof (input));
   #endif
}

ControlDispatcher::PluginGroupWindowsResponse MainComponent::controlPluginGroupWindows (const ControlDispatcher::PluginGroupWindowsRequest& request)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    using P = ControlProtocol;
    using Code = P::ErrorCode;
    if (hotkeysHeld > 0)
        return Code::serverBusy;   // the model and graph do not agree while a session is being applied
    if (request.index < 1 || request.index > MixSession::maxPluginGroups || (request.channelId && request.channelId->isNull()))
        return Code::invalidArgument;
    if (request.channelId && document.getSession().findChannel (*request.channelId) == nullptr)
        return Code::channelNotFound;

    const auto group = (size_t) (request.index - 1);
    struct Target { juce::AudioPluginInstance* plugin; juce::String title; };
    std::vector<Target> targets;
    bool hasGroup = false;
    for (const auto& channel : document.getSession().channels)
    {
        if ((request.channelId && channel.id != *request.channelId) || group >= channel.pluginGroups.size())
            continue;
        hasGroup = true;
        if (auto* chain = engine.getChannelChain (channel.id))
        {
            const auto& members = channel.pluginGroups[group];
            for (int i = 0; i < chain->getNumSlots(); ++i)
            {
                const auto& slot = chain->getSlot (i);
                if (slot.plugin != nullptr && members.contains (slot.state.slotId))
                    targets.push_back ({ slot.plugin.get(), channel.name + " - " + slot.plugin->getName() });
            }
        }
    }

    if (! hasGroup)
    {
        showStatus (trf ("플러그인 그룹 {0}이(가) 있는 마이크가 없습니다 (체인 열기 아래 '플러그인 그룹'에서 만듭니다)", juce::String (request.index)), true);
        return Code::pluginGroupNotFound;
    }
    if (targets.empty())
    {
        showStatus (trf ("플러그인 그룹 {0}에 넣은 플러그인이 없습니다", juce::String (request.index)), true);
        return Code::pluginGroupEmpty;
    }

    const bool open = request.open ? *request.open
        : ! std::any_of (targets.begin(), targets.end(), [this] (const Target& target) { return windows.isInFront (*target.plugin); });
    int count = 0;
    if (open)
    {
        preparePluginWindowForeground();   // exactly once, including when recalling existing editors
        for (const auto& target : targets)
        {
            windows.openInForeground (*target.plugin, target.title);
            ++count;
        }
        // UIPI can block SendInput, e.g. when elevated OBS is in front. Still show the editors above it.
        if (! std::any_of (targets.begin(), targets.end(), [this] (const Target& target) { return windows.isInUse (*target.plugin); }))
            for (const auto& target : targets)
                windows.raiseWithoutActivating (*target.plugin);
    }
    else
    {
        for (const auto& target : targets)
            if (windows.closeByUser (*target.plugin))
                ++count;
    }

    showStatus (open ? trf ("플러그인 그룹 {0} 화면 열림", juce::String (request.index))
                     : trf ("플러그인 그룹 {0} 화면 닫힘", juce::String (request.index)));
    return P::PluginGroupWindowsResult { request.index, open, count };
}

void MainComponent::togglePluginGroupWindows (int group)
{
    struct Target { juce::AudioPluginInstance* plugin; juce::String title; };
    std::vector<Target> targets;
    bool hasGroup = false;
    for (const auto& channel : document.getSession().channels)
    {
        if (group >= (int) channel.pluginGroups.size())
            continue;
        hasGroup = true;
        if (auto* chain = engine.getChannelChain (channel.id))
        {
            const auto& members = channel.pluginGroups[(size_t) group];
            for (int i = 0; i < chain->getNumSlots(); ++i)
            {
                const auto& slot = chain->getSlot (i);
                if (slot.plugin != nullptr && members.contains (slot.state.slotId))
                    targets.push_back ({ slot.plugin.get(), channel.name + " - " + slot.plugin->getName() });
            }
        }
    }

    if (! hasGroup)
    {
        showStatus (trf ("플러그인 그룹 {0}이(가) 있는 마이크가 없습니다 (체인 열기 아래 '플러그인 그룹'에서 만듭니다)", juce::String (group + 1)), true);
        return;
    }
    if (targets.empty())
    {
        showStatus (trf ("플러그인 그룹 {0}에 넣은 플러그인이 없습니다", juce::String (group + 1)), true);
        return;
    }

    const bool close = std::any_of (targets.begin(), targets.end(), [this] (const Target& target) { return windows.isInUse (*target.plugin); });
    for (const auto& target : targets)
        if (close)
            windows.closeByUser (*target.plugin);
        else
            windows.openInForeground (*target.plugin, target.title);

    showStatus (close ? trf ("플러그인 그룹 {0} 화면 닫힘", juce::String (group + 1))
                      : trf ("플러그인 그룹 {0} 화면 열림", juce::String (group + 1)));
}

void MainComponent::layoutFxDrawer()
{
    // the drawer is as tall as its content (a long chain, many mics): the viewport scrolls it
    const int width = fxDrawerViewport.getWidth();
    const int bar = fxDrawerViewport.getScrollBarThickness();
    const bool scrolls = fxDrawer.getPreferredHeight (width - bar) > fxDrawerViewport.getHeight();
    const int contentWidth = juce::jmax (1, width - (scrolls ? bar : 0));
    fxDrawer.setSize (contentWidth, juce::jmax (fxDrawerViewport.getHeight(), fxDrawer.getPreferredHeight (contentWidth)));
}

void MainComponent::muteGroupsChanged()
{
    using Group = MuteGroups::Group;
    const bool allMics = muteGroups.isAllMuted (Group::mic), allFx = muteGroups.isAllMuted (Group::fx);
    const bool micGroup = muteGroups.isMuted (Group::mic), fxGroup = muteGroups.isMuted (Group::fx);
    topBar.setMuteState (allMics, micGroup, allFx, fxGroup);

    for (auto& card : cards)
        card->setMuteState (allMics, micGroup);

    fxDrawer.setMuteState (allFx, fxGroup);

    // everything of a kind says so before its group does
    const auto mic = allMics ? tr ("모든 마이크") : micGroup ? tr ("마이크 뮤트그룹") : juce::String();
    const auto fx = allFx ? tr ("모든 FX") : fxGroup ? tr ("FX 뮤트그룹") : juce::String();
    showStatus (mic.isEmpty() && fx.isEmpty() ? tr ("뮤트 해제")
                : trf ("{0} 뮤트 중", (mic.isNotEmpty() && fx.isNotEmpty() ? mic + ko ("·") + fx : mic + fx)));
}

void MainComponent::hotkeyPressed (int id)
{
    if (hotkeysHeld > 0)
        return;   // a session is going in: the model and the graph do not agree yet

    switch (id)
    {
        case 1: toggleMuteGroup (MuteGroups::Group::mic); break;
        case 2: toggleMuteGroup (MuteGroups::Group::fx); break;
        case 3: if (onToggleWindow) onToggleWindow(); break;
        case allMicsHotkeyId: toggleMuteAll (MuteGroups::Group::mic); break;
        case allFxHotkeyId: toggleMuteAll (MuteGroups::Group::fx); break;

        default:
            // 4 .. 3 + maxPluginGroups: plugin group 1 .. 5 on every mic channel at once
            if (id >= firstPluginGroupHotkeyId && id < firstPluginGroupHotkeyId + MixSession::maxPluginGroups)
            {
                togglePluginGroupEverywhere (id - firstPluginGroupHotkeyId);
            }
            else if (id >= firstMasterPluginGroupHotkeyId && id < firstMasterPluginGroupHotkeyId + MixSession::maxPluginGroups)
            {
                toggleMasterPluginGroup (id - firstMasterPluginGroupHotkeyId);
            }
            else if (id >= firstPluginGroupWindowHotkeyId && id < firstMasterPluginGroupHotkeyId)
            {
                togglePluginGroupWindows (id - firstPluginGroupWindowHotkeyId);
            }
            else
            {
                // then one mic / FX ON/OFF by its number
                auto kind = TrackHotkeys::Kind::mic;
                int number = 0;

                if (TrackHotkeys::fromId (id, kind, number))
                    if (const auto text = TrackHotkeys::toggle (document, kind, number); text.isNotEmpty())
                        showStatus (text);
            }

            break;
    }
}

void MainComponent::toggleMuteAll (MuteGroups::Group group)
{
    if (hotkeysHeld > 0)
        return;   // a session is going in, as for the hotkeys

    // everything of that kind on / off; its mute group stays as it is, so releasing gives back exactly what was muted
    // before (a group muted then stays muted) - and pressing it while only the group is muted mutes everything,
    // never lets the group's members go
    muteGroups.setAll (group, ! muteGroups.isAllMuted (group));
}

void MainComponent::toggleMuteGroup (MuteGroups::Group group)
{
    if (hotkeysHeld > 0)
        return;   // a session is going in, as for the hotkeys

    // nobody in the group: lighting the switch while silencing nothing would mislead - say where the marks are
    if (! muteGroups.isMuted (group) && ! muteGroups.hasMembers (group))
    {
        if (group == MuteGroups::Group::fx)
        {
            showStatus (tr ("FX 뮤트그룹에 넣은 FX가 없습니다 - FX마다 '뮤트그룹'을 켜세요"), true);
            if (drawer != Drawer::fx)
                showDrawer (Drawer::fx);
        }
        else
        {
            showStatus (tr ("마이크 뮤트그룹에 넣은 마이크가 없습니다 - 마이크 카드의 '뮤트그룹'을 켜세요"), true);
        }
        return;
    }

    muteGroups.toggle (group);
}

void MainComponent::showSettingsDialog()
{
    juce::Component::SafePointer<MainComponent> safe (this);
    SettingsDialog::show (engine, settings, this, [safe] { if (safe != nullptr) safe->deviceChosen(); },
                          [safe] { if (safe != nullptr) safe->registerHotkeys(); },
                          [safe] (bool capturing)
                          {
                              if (safe == nullptr) return;
                              // the key being chosen must not fire its current action
                              if (capturing)
                                  for (int id = 1; id <= lastHotkeyId; ++id)
                                      safe->hotkeys.clear (id);
                              else
                                  safe->registerHotkeys();
                          },
                          [safe] { return safe != nullptr ? safe->getExternalControlStatus() : ControlServer::Status {}; },
                          [safe] (bool on)
                          {
                              if (safe != nullptr && safe->onExternalControlEnabled)
                                  safe->onExternalControlEnabled (on);
                          },
                          {},
                          [safe] { if (safe != nullptr) safe->deviceChanged(); },   // a failed open: shown, not chosen
                          [safe]
                          {
                              return safe != nullptr ? TrackHotkeys::settingsRows (safe->document.getSession(), safe->settings)
                                                     : std::vector<TrackHotkeys::Track>();
                          },
                          [safe] { if (safe != nullptr && safe->onRestartApp) safe->onRestartApp(); },
                          [safe]
                          {
                              if (safe == nullptr) return;
                              safe->settings.saveIfNeeded();
                              const bool shown = safe->settings.getMonitorOffButton();
                              const bool off = shown && safe->settings.getMonitorOff();
                              const bool wasOff = safe->engine.isMonitorMuted();
                              safe->engine.setMonitorMuted (off);
                              safe->topBar.setMonitorState (shown, off);
                              if (! shown && wasOff)
                                  safe->showStatus (tr ("모니터링 켜짐"));
                              safe->resized();
                          },
                          [safe] { if (safe != nullptr) safe->resized(); },
                          [safe]
                          {
                              if (safe == nullptr) return;
                              safe->settings.saveIfNeeded();
                              safe->layoutCards();   // the add buttons lock or free right away
                          });
}

} // namespace gocue::livemix
