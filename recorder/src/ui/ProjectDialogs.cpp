#include "MainComponent.h"
#include "storage/RecoveryScanner.h"
#include "ShortcutSettingsPanel.h"
#include <algorithm>

namespace gocue::recorder
{
namespace
{
juce::Result projectFolderStatus(const juce::File& folder)
{
    const auto name = ProductIdentity::projectFileName();
    return folder.getChildFile(name).exists() || folder.getChildFile(name + ".bak").exists()
        || folder.getChildFile("media").exists() || folder.getChildFile("journal").exists() || folder.getChildFile("recovery").exists()
        ? juce::Result::fail(ko("이미 프로젝트 자료가 있는 폴더입니다. 새 폴더를 선택하세요.")) : juce::Result::ok();
}
class MarkerPrompt final : public juce::AlertWindow
{
public:
    MarkerPrompt(Sample at, unsigned Fs, juce::Component* parent)
        : AlertWindow(ko("마커 추가"), ko("마커 이름을 입력하세요. 위치 ") + formatMarkerTime(at, Fs), juce::MessageBoxIconType::NoIcon, parent)
    {}
    MarkerColourSwatches colours; // AlertWindow does not own its custom components.
};
class FormWindow : public juce::DocumentWindow
{
public:
    explicit FormWindow(const juce::String& title) : DocumentWindow(title, Palette::background, closeButton) { setUsingNativeTitleBar(true); setResizable(false, false); }
    std::function<void()> onClosed;
    std::function<bool(const juce::KeyPress&, juce::Component*)> onShortcut;
    void closeButtonPressed() override { setVisible(false); if (onClosed) onClosed(); }
    bool keyPressed(const juce::KeyPress& key) override
    { return onShortcut && onShortcut(key, juce::Component::getCurrentlyFocusedComponent()); }
};
class SettingsForm : public juce::Component
{
public:
    AudioSettingsPanel audio; CameraSettingsPanel camera;
    ShortcutSettingsPanel shortcuts;
    juce::TabbedComponent tabs {juce::TabbedButtonBar::TabsAtTop};
    juce::Viewport audioScroll, cameraScroll;
    juce::TextButton apply {ko("적용")}, close {ko("닫기")}; juce::Label error;
    SettingsForm(const UserSettings& s, const RecorderProject& p, const RecorderAudioEngine::DeviceInfo& d, CameraSettingsPanel::CalibrationMatcher matcher)
        : audio(s, p, d), camera(s, p, std::move(matcher)), shortcuts(s)
    {
        audioScroll.setViewedComponent(&audio, false); cameraScroll.setViewedComponent(&camera, false);
        tabs.addTab(ko("오디오 장치"), Palette::card, &audioScroll, false); tabs.addTab(ko("카메라"), Palette::card, &cameraScroll, false);
        tabs.addTab(ko("단축키"), Palette::card, &shortcuts, false); tabs.setOutline(1); tabs.setTabBarDepth(34);
        addAndMakeVisible(tabs); addAndMakeVisible(apply); addAndMakeVisible(close); addAndMakeVisible(error); error.setColour(juce::Label::textColourId, Palette::dimText);
    }
    void resized() override
    {
        auto a = getLocalBounds().reduced(10); auto buttons = a.removeFromBottom(36); close.setBounds(buttons.removeFromRight(80).reduced(2)); apply.setBounds(buttons.removeFromRight(80).reduced(2));
        error.setBounds(a.removeFromBottom(44)); tabs.setBounds(a);
        audio.setSize(juce::jmax(500, audioScroll.getWidth() - 16), 588); camera.setSize(juce::jmax(500, cameraScroll.getWidth() - 16), 500);
    }
};
class NewProjectForm : public juce::Component
{
public:
    juce::Label nameLabel, folderLabel, fpsLabel, error;
    juce::TextEditor name, folder;
    juce::ComboBox fps;
    juce::TextButton browse {ko("폴더 선택")}, create {ko("새 프로젝트")}, cancel {ko("취소")}, open {ko("기존 프로젝트 열기…")};
    std::unique_ptr<juce::FileChooser> chooser;
    bool folderError = false;
    NewProjectForm()
    {
        for (auto* l : {&nameLabel, &folderLabel, &fpsLabel, &error}) addAndMakeVisible(l);
        nameLabel.setText(ko("이름"), juce::dontSendNotification); folderLabel.setText(ko("로컬 폴더"), juce::dontSendNotification); fpsLabel.setText(ko("프레임레이트"), juce::dontSendNotification);
        addAndMakeVisible(name); addAndMakeVisible(folder); addAndMakeVisible(fps); for (auto* b : {&browse, &create, &cancel, &open}) addAndMakeVisible(b);
        name.setText(ko("새 프로젝트")); fps.addItem("30", 30); fps.addItem("60", 60); fps.setSelectedId(30);
        name.setSelectAllWhenFocused(true);
        name.onReturnKey = [this] { create.triggerClick(); };
        name.onEscapeKey = [this] { cancel.triggerClick(); };
        folder.onReturnKey = [this] { create.triggerClick(); };
        folder.onEscapeKey = [this] { cancel.triggerClick(); };
        folder.onTextChange = [this] { if (folderError) { folderError = false; error.setText({}, juce::dontSendNotification); resized(); } };
        browse.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser>(ko("프로젝트를 저장할 로컬 폴더"), juce::File(), juce::String()); const juce::Component::SafePointer<NewProjectForm> safe(this);
            chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [safe](const juce::FileChooser& choice)
            { if (safe) { const auto path = choice.getResult(); if (path != juce::File()) safe->folder.setText(path.getFullPathName()); safe->chooser.reset(); } });
        };
    }
    void resized() override
    {
        auto a = getLocalBounds().reduced(20); auto row = a.removeFromTop(42); nameLabel.setBounds(row.removeFromLeft(118)); name.setBounds(row.reduced(2));
        row = a.removeFromTop(42); folderLabel.setBounds(row.removeFromLeft(118)); browse.setBounds(row.removeFromRight(112).reduced(2)); folder.setBounds(row.reduced(2));
        if (folderError) error.setBounds(a.removeFromTop(40).withTrimmedLeft(118));
        row = a.removeFromTop(42); fpsLabel.setBounds(row.removeFromLeft(118)); fps.setBounds(row.removeFromLeft(140).reduced(2));
        if (!folderError) error.setBounds(a.removeFromTop(40));
        row = a.removeFromBottom(40); cancel.setBounds(row.removeFromRight(86).reduced(2)); create.setBounds(row.removeFromRight(140).reduced(2));
        open.setBounds(row.removeFromLeft(190).reduced(2));
    }
};
}
void MainComponent::promptMarker()
{
    if (markerWindow || closeAction || fileWork.valid() || importBusy() || !session.lifecycleState()->acceptsCommands()
        || (settingsWindow && settingsWindow->isVisible()) || (projectWindow && projectWindow->isVisible())
        || (!session.recording() && document.isRecordingStructureLocked())) return;
    const auto at = session.recording() ? session.takeController().placementSample() + session.elapsed() : session.playhead();
    const auto defaultName = session.defaultMarkerName();
    const auto project = document.getProject().projectId;
    auto window = std::make_unique<MarkerPrompt>(at, document.getProject().Fs, this);
    window->addTextEditor("markerName", defaultName, ko("이름"));
    window->addCustomComponent(&window->colours);
    window->addButton(ko("확인"), 1, juce::KeyPress(juce::KeyPress::returnKey));
    window->addButton(ko("취소"), 0, juce::KeyPress(juce::KeyPress::escapeKey));
    window->centreAroundComponent(this, window->getWidth(), window->getHeight());
    markerWindow = window.get(); markerProject = project;
    const juce::Component::SafePointer<MainComponent> safe(this);
    const juce::Component::SafePointer<MarkerPrompt> prompt(window.get());
    window->enterModalState(true, juce::ModalCallbackFunction::create([safe, prompt, project, at, defaultName](int result)
    {
        if (!safe || !prompt || safe->markerWindow.getComponent() != prompt.getComponent()) return;
        safe->markerWindow = nullptr;
        if (result != 1 || safe->closeAction || project != safe->document.getProject().projectId) return;
        const auto name = prompt->getTextEditorContents("markerName");
        safe->session.addMarker(name.trim().isEmpty() ? defaultName : name, at, prompt->colours.selected());
        safe->refreshPending = true;
    }), true);
    auto* editor = window->getTextEditor("markerName");
    window.release(); // modal manager owns deletion after the asynchronous callback
    editor->grabKeyboardFocus(); editor->selectAll();
}
void MainComponent::dismissMarkerPrompt()
{
    auto prompt = markerWindow; markerWindow = nullptr;
    if (prompt) { prompt->exitModalState(0); prompt.deleteAndZero(); }
}
void MainComponent::initialiseProject(const juce::File& explicitPath, bool promptIfMissing, bool connectDevices)
{
    devicesEnabled = connectDevices;
    promptAfterStartupOpen = promptIfMissing && explicitPath == juce::File();
    if (explicitPath != juce::File()) openProject(explicitPath);
    else if (!settings.get().recentProjects.isEmpty()) openProject(juce::File(settings.get().recentProjects[0]));
    else
    {
        promptAfterStartupOpen = false;
        if (promptIfMissing) newProjectDialog();
        connectDevicesFromSettings();
    }
    if (promptAfterStartupOpen && !fileWork.valid())
    {
        promptAfterStartupOpen = false;
        if (document.getFile() == juce::File()) newProjectDialog();
        connectDevicesFromSettings();
    }
}
void MainComponent::applyDeviceSettings()
{
    if (session.configuring())
    {
        setNoticeText(*settingsError, ko("이전 변경을 적용한 뒤 이어서 적용합니다."), NoticeKind::information);
        return;
    }
    // Each tab owns only its device choices. Rebase queued edits on the latest microphone cards and other tab.
    auto next = settings.get();
    if (pendingAudio)
    {
        next.asioDeviceId = pendingAudio->asioDeviceId;
        next.preferredSampleRate = pendingAudio->preferredSampleRate;
        next.bufferSize = pendingAudio->bufferSize;
        next.physicalInputs = pendingAudio->physicalInputs;
        next.stereoSlots = pendingAudio->stereoSlots;
        next.output = pendingAudio->output;
        next.audioDefaultsApplied = pendingAudio->audioDefaultsApplied;
    }
    if (pendingCameras)
    {
        next.cameraEnabled = pendingCameras->cameraEnabled;
        next.cameraDeviceIds = pendingCameras->cameraDeviceIds;
        next.cameraModes = pendingCameras->cameraModes;
    }
    using Devices = RecorderSession::Devices;
    const auto scope = !pendingCameras ? Devices::audio : !pendingAudio ? Devices::cameras : Devices::all;
    pendingAudio.reset(); pendingCameras.reset();
    const auto result = audioPanel->configure(session, std::move(next), settings.get(), scope);
    setNoticeText(*settingsError, result.failed() ? result.getErrorMessage() : ko("장치를 연결하는 중입니다."),
                  result.failed() ? NoticeKind::failure : NoticeKind::information);
    if (result.wasOk()) banner.clear();
}
void MainComponent::showSettings()
{
    if (session.busy() || importBusy() || closeAction) return; session.enterTimeline(false); audioPanel = nullptr; cameraPanel = nullptr; settingsError = nullptr; settingsWindow.reset();
    auto window = std::make_unique<FormWindow>(ko("설정"));
    window->onShortcut = [this](const juce::KeyPress& key, juce::Component* origin) { return routeShortcut(key, origin); };
    window->onClosed = [this] { if (timeline) session.enterTimeline(true); }; settingsWindow = std::move(window);
    auto* content = new SettingsForm(settings.get(), document.getProject(), session.deviceInfo(),
        [this](const UserSettings& s) { return session.calibrationMatches(s); });
    audioPanel = &content->audio; cameraPanel = &content->camera; settingsError = &content->error;
    settingsWindow->setContentOwned(content, true);
    // The audio tab lays out four microphone slots per page (588 px); make them visible without scrolling.
    settingsWindow->centreAroundComponent(this, 720, (std::min)(724, juce::Desktop::getInstance().getDisplays().getPrimaryDisplay() != nullptr
        ? juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()->userArea.getHeight() - 60 : 724));
    content->audio.onChanged = [this](UserSettings s) { pendingAudio = std::move(s); applyDeviceSettings(); };
    content->audio.onControlPanel = [this, content]
    { session.stopPlayback(); const auto result = session.audioEngine().showControlPanel(); if (result.failed()) setNoticeText(content->error, result.getErrorMessage(), NoticeKind::failure); else session.configure(settings.get(), RecorderSession::Devices::audio); };
    content->apply.onClick = [this, content]
    {
        if (content->tabs.getCurrentTabIndex() == 2)
        {
            const auto next = content->shortcuts.read(settings.get()); const auto result = settings.set(next);
            setNoticeText(content->error, result.failed() ? result.getErrorMessage() : ko("단축키를 적용했습니다."), result.failed() ? NoticeKind::failure : NoticeKind::success);
            if (result.wasOk()) { persistSettings(); refreshPending = true; }
            return;
        }
        const bool cameraTab = content->tabs.getCurrentTabIndex() == 1;
        const auto s = cameraTab ? content->camera.read(settings.get()) : content->audio.read(settings.get());
        const auto result = cameraTab
            ? (content->camera.scanning() ? juce::Result::fail(ko("카메라 목록을 확인하는 중입니다.")) : validateCameraSettings(s, content->camera.catalog()))
            : validateAudioSettings(s, session.deviceInfo(), document.getProject());
        if (result.failed()) { setNoticeText(content->error, result.getErrorMessage(), NoticeKind::failure); return; }
        (cameraTab ? pendingCameras : pendingAudio) = s;
        applyDeviceSettings();
    };
    content->close.onClick = [this] { settingsWindow->closeButtonPressed(); }; settingsWindow->setVisible(true); styleRecorderWindow(*settingsWindow);
    if (auto* device = content->audio.findChildWithID("audioDevice"); device && device->isEnabled()) device->grabKeyboardFocus();
    else for (int i = 0; i < content->tabs.getNumTabs(); ++i)
        if (auto* tab = content->tabs.getTabbedButtonBar().getTabButton(i); tab && tab->isEnabled()) { tab->grabKeyboardFocus(); break; }
}
void MainComponent::newProjectDialog()
{
    if (closeAction || demo) return;
    if (projectWindow && projectWindow->isVisible()) { projectWindow->toFront(true); return; }
    dismissMarkerPrompt();
    auto window = std::make_unique<FormWindow>(ko("새 프로젝트"));
    window->onShortcut = [this](const juce::KeyPress& key, juce::Component* origin) { return routeShortcut(key, origin); };
    projectWindow = std::move(window); auto* content = new NewProjectForm(); projectWindow->setContentOwned(content, true); projectWindow->centreAroundComponent(this, 700, 270);
    if (!settings.get().recentProjects.isEmpty())
    {
        const auto folder = juce::File(settings.get().recentProjects[0]).getParentDirectory();
        if (folder.isDirectory() && projectFolderStatus(folder).wasOk()) content->folder.setText(folder.getFullPathName());
    }
    content->cancel.onClick = [this] { projectWindow->setVisible(false); };
    content->open.onClick = [this] { chooseOpen(); };
    content->create.onClick = [this, content]
    {
        content->folderError = false; content->error.setColour(juce::Label::textColourId, Palette::text); content->resized();
        if (session.busy() || fileWork.valid() || importBusy() || closeAction)
        { content->error.setText(ko("장치 연결과 현재 작업이 끝난 뒤 새 프로젝트를 만드세요."), juce::dontSendNotification); return; }
        const auto path = content->folder.getText().trim(), name = content->name.getText().trim();
        if (name.isEmpty() || !juce::File::isAbsolutePath(path) || path.startsWith("\\\\") || path.startsWith("//")) { content->error.setText(ko("프로젝트 이름과 로컬 폴더를 입력하세요."), juce::dontSendNotification); return; }
        if (const auto result = projectFolderStatus(juce::File(path)); result.failed())
        { content->folderError = true; setNoticeText(content->error, result.getErrorMessage(), NoticeKind::failure); content->resized(); return; }
        createProject(name, juce::File(path), unsigned(content->fps.getSelectedId())); projectWindow->setVisible(false);
    }; projectWindow->setVisible(true); styleRecorderWindow(*projectWindow); projectWindow->toFront(true); content->name.grabKeyboardFocus(); content->name.selectAll();
}
void MainComponent::beforeSwitch(std::function<void()> action)
{
    if (session.busy() || fileWork.valid() || importBusy() || closeAction) { showError(ko("녹화·오디오 불러오기와 저장이 끝난 뒤 프로젝트를 변경하세요."), NoticeKind::information); return; }
    dismissMarkerPrompt();
    session.stopPlayback();
    if (document.isDirty() && document.getFile() != juce::File())
    {
        afterSave = std::move(action);
        saveProject();
    }
    else action();
}
void MainComponent::projectMenu()
{
    juce::PopupMenu menu; menu.addItem(1, ko("새 프로젝트")); menu.addItem(2, ko("프로젝트 열기")); menu.addItem(3, ko("저장") + " (" + settings.get().shortcuts[RecorderCommand::saveProject] + ")"); menu.addSeparator();
    int i = 100; for (const auto& file : settings.get().recentProjects) menu.addItem(i++, juce::File(file).getParentDirectory().getFileName());
    const juce::Component::SafePointer<MainComponent> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(recordView.projectButton), [safe](int id)
    {
        if (!safe) return; if (id == 1) safe->beforeSwitch([safe] { if (safe) safe->newProjectDialog(); });
        else if (id == 2) safe->chooseOpen(); else if (id == 3) safe->saveProject();
        else if (id >= 100 && id - 100 < safe->settings.get().recentProjects.size()) safe->openProject(juce::File(safe->settings.get().recentProjects[id - 100]));
    });
}
void MainComponent::createProject(const juce::String& name, const juce::File& folder, unsigned fps)
{
    if (session.busy() || fileWork.valid() || importBusy() || closeAction) return; const auto path = folder.getFullPathName();
    if (name.trim().isEmpty() || path.startsWith("\\\\") || path.startsWith("//") || (fps != 30 && fps != 60)) { showError(ko("프로젝트 이름·로컬 폴더·프레임레이트를 확인하세요.")); return; }
    // A modeless new-project form can outlive edits to the current project.
    beforeSwitch([this, name, folder, fps]
    {
        FileResult context; context.opening = true; context.file = folder.getChildFile(ProductIdentity::projectFileName());
        startFileWork(context, [context, name, folder, fps]() mutable
        {
            context.loaded.name = name; context.loaded.fps = {fps, 1};
            context.result = projectFolderStatus(folder);
            if (context.result.wasOk()) context.result = RecorderSerializer::writeCheckpoint(context.file, context.loaded, context.info);
            return context;
        });
        refreshPending = true;
    });
}
void MainComponent::chooseOpen()
{
    if (chooser) return; chooser = std::make_unique<juce::FileChooser>(ko("프로젝트 열기"), juce::File(), "*" + ProductIdentity::projectExtension()); const juce::Component::SafePointer<MainComponent> safe(this);
    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [safe](const juce::FileChooser& c) { if (safe) { const auto path = c.getResult(); safe->chooser.reset(); if (path != juce::File()) safe->openProject(path); } });
}
void MainComponent::openProject(const juce::File& path)
{
    openProjectFile(path, false);
}
void MainComponent::openProjectFile(const juce::File& path, bool retry)
{
    // Media, both journals and the recovery commits belong to one project
    // per folder. A copied .recorder cannot safely share that history.
    if (path != path.getParentDirectory().getChildFile(ProductIdentity::projectFileName()))
    {
        showError(ko("저장한 프로젝트를 읽을 수 없습니다.") + " " + ko("프로젝트 열기") + " · " + ProductIdentity::projectFileName());
        return;
    }
    beforeSwitch([this, path, retry]
    {
        if (projectWindow) projectWindow->setVisible(false);
        if (path == document.getFile())
        {
            // RecoveryScanner needs the same exclusive project writer lock.
            const auto stopped = stopJournal();
            if (stopped.failed()) { attachJournal(); showError(stopped.getErrorMessage()); return; }
        }
        session.lifecycleState()->set(RecorderLifecycle::recovering, true);
        session.lifecycleState()->invalidate();
        banner.clear();
        FileResult context; context.opening = true; context.file = path; context.retry = retry;
        if (!startFileWork(context, [context, recentStartup = promptAfterStartupOpen]() mutable
        {
            const auto folder = context.file.getParentDirectory();
            // Scanning an empty recent folder would create locks and prevent its reuse.
            if (recentStartup && projectFolderStatus(folder).wasOk())
            {
                context.result = juce::Result::fail(ko("저장한 프로젝트를 읽을 수 없습니다."));
                return context;
            }
            RecoveryReport recovered;
            context.result = RecoveryScanner().run(folder, recovered);
            if (context.result.wasOk())
            {
                context.loaded = std::move(recovered.project); context.info = recovered.checkpointInfo;
                const bool repaired = recovered.usedBackup || recovered.replayedEdits || recovered.registryCommits
                    || recovered.changedTakes || recovered.addedClips || recovered.ignoredEditTail || recovered.ignoredTakeTail
                    || recovered.checkpoint.isAChildOf(folder.getChildFile("recovery"));
                if (repaired) context.info.recoveryMessage = recorderFaultText(RecorderFault::recovery);
            }
            return context;
        })) attachJournal();
        refreshPending = true;
    });
}
void MainComponent::saveProject() { if (document.getFile() == juce::File()) newProjectDialog(); else saveTo(document.getFile()); }
void MainComponent::saveTo(const juce::File& path)
{
    if (fileWork.valid() || importBusy() || session.busy()) return; const auto snapshot = document.snapshot();
    FileResult context; context.file = path; context.written = snapshot;
    startFileWork(context, [context, save = document.checkpointWriter(path)]() mutable { context.result = save(); return context; }); refreshPending = true;
}
}
