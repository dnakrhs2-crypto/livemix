#include "MainComponent.h"
#include "app/RecorderUpdater.h"
#include "storage/RecoveryScanner.h"
#include "storage/IoHealth.h"
#include "ExportDialog.h"
#include "ShortcutSettingsPanel.h"
#include <chrono>

namespace gocue::recorder
{
namespace { template<class T> bool completed(std::future<T>& f) { return f.valid() && f.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready; } }
MainComponent::MainComponent(RecorderDocument& d, RecorderSettings& s, TakeController::VideoFactory factory) : document(d), settings(s), timelineView(d), session(d, std::move(factory)), audioImporter(d)
{
    addAndMakeVisible(recordView); addChildComponent(timelineView); setWantsKeyboardFocus(true); addKeyListener(this);
    juce::Desktop::getInstance().addFocusChangeListener(this);
    recordView.projectButton.onClick = [this] { projectMenu(); };
    recordView.recordTab.onClick = [this] { setTimeline(false); }; recordView.timelineTab.onClick = [this] { setTimeline(true); };
    recordView.settingsButton.onClick = [this] { showSettings(); };
    recordView.importButton.onClick = [this] { importAudio(); };
    addChildComponent(audioImporter); audioImporter.setCompact(true);
    audioImporter.onStatusChanged = [this](const juce::String& message, NoticeKind kind)
    { showError(message + (kind == NoticeKind::success ? importPlacement : juce::String()), kind); };
    audioImporter.onBusyChanged = [this] { audioImporter.setVisible(importBusy()); publishLifecycle(); refreshPending = true; };
    audioImporter.onImported = [this](const MediaAsset& asset, const CachedImportedAudio& cache)
    {
        timelineView.setLoadedPeaks(asset.assetId, ImportedAudioCache::peakSnapshot(cache), 0);
        session.refreshPlaybackPlan(); setTimeline(true);
        const auto snapshot = document.snapshot(); const auto& tracks = snapshot->tracks;
        for (unsigned row = 0; row < tracks.size(); ++row) for (const auto& clip : tracks[row].clips.items())
            if (clip.assetId == asset.assetId)
            {
                document.setSelection({clip.clipId}); timelineView.selectionChanged();
                session.scrub(clip.timelineStartSample, true);
                timelineView.reveal(clip.timelineStartSample); timelineView.revealTrack(tracks[row].trackId);
            }
    };
    recordView.startButton.onClick = [this] { recordClicked(); }; recordView.stopButton.onClick = [this] { stopClicked(); };
    recordView.markerButton.onClick = [this] { promptMarker(); };
    timelineView.onAddMarkerRequested = [this] { promptMarker(); };
    recordView.onArm = [this](unsigned i, bool on)
    { const auto r = session.audioEngine().arm(i, on); if (r.failed()) showError(r.getErrorMessage()); else { auto next = settings.get(); next.microphoneArmed[i] = on; settings.set(next); session.updateMicrophoneSettings(next); persistSettings(); if (cameraPanel) cameraPanel->setSettings(next); } refreshPending = true; };
    recordView.onMonitor = [this, mask = std::uint8_t{0}](unsigned i, bool on) mutable { mask = std::uint8_t(on ? mask | (1u << i) : mask & ~(1u << i)); session.setMonitoring(mask); };
    recordView.onName = [this](unsigned i, const juce::String& name) { auto next = settings.get(); next.microphoneNames[i] = name; settings.set(next); session.updateMicrophoneSettings(next); persistSettings(); };
    recordView.onRotate = [this](unsigned i)
    { auto next = settings.get(); next.cameraRotation[i] = (next.cameraRotation[i] + 90) % 360; if (settings.set(next).wasOk()) { session.setCameraRotation(next); persistSettings(); } refreshPending = true; };
    auto& t = timelineView.transport; t.play.onClick = [this] { session.play(); }; t.stop.onClick = [this] { session.stopPlayback(); }; t.beginning.onClick = [this] { session.goToStart(); };
    timelineView.onScrub = [this](Sample at, bool released) { session.scrub(at, released); };
    timelineView.onListeningChanged = [this] { session.refreshPlaybackPlan(); };
    timelineView.onGlobalKey = [this](const juce::KeyPress& key, juce::Component* origin) { return keyPressed(key, origin); };
    session.onConfigured = [this](const juce::Result& result, const UserSettings& s)
    {
        auto applied = s; applied.shortcuts = settings.get().shortcuts;
        settings.set(applied); persistSettings(); if (result.failed()) showError(result.getErrorMessage()); else banner.clear();
        if (audioPanel && !pendingAudio) { audioPanel->setSettings(applied); audioPanel->setDeviceInfo(session.deviceInfo()); }
        if (cameraPanel) cameraPanel->setSettings(s);
        if (settingsError) setNoticeText(*settingsError, result.wasOk() ? ko("설정을 적용했습니다.") : result.getErrorMessage(), result.wasOk() ? NoticeKind::success : NoticeKind::failure);
        refreshPending = true;
        if (pendingAudio || pendingCameras) applyDeviceSettings();
    };
    session.onPeaks = [this](const Id& id, auto peaks, unsigned channel) { timelineView.setPeaks(id, peaks, channel); };
    session.onLoadedPeaks = [this](const Id& id, auto peaks, unsigned channel) { timelineView.setLoadedPeaks(id, std::move(peaks), channel); };
    document.onChanged = [this]
    {
        if (markerWindow && markerProject != document.getProject().projectId) dismissMarkerPrompt();
        refreshPending = true; publishLifecycle();
    };
    exportDialog = std::make_unique<ExportDialog>(document, session, recordView.exportButton, [this](const juce::String& text) { showError(text, NoticeKind::information); });
    exportDialog->onShortcut = [this](const juce::KeyPress& key, juce::Component* origin) { return routeShortcut(key, origin); };
    aboutButton.setButtonText(ko("앱 정보")); updateButton.setButtonText(ko("업데이트")); retryButton.setButtonText(ko("마무리 재시도"));
    for (auto* button : {&aboutButton, &updateButton, &retryButton})
    { addAndMakeVisible(button); button->getProperties().set("recorderFontSize", 11.5f); }
    for (auto& label : footerLabels)
    {
        addAndMakeVisible(label); label.setFont(recorderFont(11.5f, juce::Font::bold));
        label.setBorderSize(juce::BorderSize<int>(0, 9, 0, 9)); label.setMinimumHorizontalScale(1);
    }
    aboutButton.onClick = [] { RecorderUpdater::showAboutDialog(); };
    updateButton.onClick = [this] { checkForUpdates(); };
    retryButton.onClick = [this] { if (closeAction) { closeCommitRequested = false; persistSettings(); continueClose(); } else retryFinalization(); };
    publishLifecycle();
    setSize(1180, 780); refresh(); startTimer(10);
}
MainComponent::~MainComponent()
{
    stopTimer(); dismissMarkerPrompt(); document.onChanged = nullptr; removeKeyListener(this);
    juce::Desktop::getInstance().removeFocusChangeListener(this);
    if (shortcutFocus) shortcutFocus->removeKeyListener(this);
    audioImporter.onImported = {}; audioImporter.onStatusChanged = {}; audioImporter.onBusyChanged = {};
    audioImporter.shutdown(); importStarting = false; publishLifecycle();
    session.onConfigured = {}; session.onPeaks = {}; session.onLoadedPeaks = {}; session.onThumbnails = {};
    exportDialog.reset(); // cancels/joins a running export and releases the session's exporting gate before the wait below
    session.requestShutdown();
    if (fileWork.valid()) { const auto r = collectFileWork(); if (r.written) document.checkpointFinished(r.written, r.file, r.result); }
    session.lifecycleState()->end(RecorderLifecycle::recovering);
    // JUCE can enter shutdown directly (automation/OS quit). Keep the owner and
    // HWNDs alive until its collection and durable workers have returned.
    while (!session.readyForShutdownCommit()) { session.tick(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    if (document.isDirty() && document.getFile() != juce::File())
    {
        const auto saved = document.saveCheckpoint(document.getFile());
        if (saved.failed()) { juce::Logger::writeToLog(saved.getErrorMessage()); if (auto* app = juce::JUCEApplication::getInstance()) app->setApplicationReturnValue(1); }
    }
    if (settingsWork.valid()) try { const auto r = settingsWork.get(); if (r.failed()) juce::Logger::writeToLog(r.getErrorMessage()); }
    catch (const std::exception& e) { juce::Logger::writeToLog(juce::String::fromUTF8(e.what())); }
    catch (...) { juce::Logger::writeToLog("Unknown settings completion exception"); }
    session.releaseForShutdown();
    while (!session.shutdownComplete()) { session.tick(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    settingsWindow.reset(); projectWindow.reset();
}
void MainComponent::paint(juce::Graphics& g)
{
    const auto footer = getLocalBounds().removeFromBottom(30);
    g.setColour(Palette::card); g.fillRect(footer);
    g.setColour(Palette::line); g.fillRect(footer.withHeight(1));
    for (unsigned i = 0; i < footerLabels.size(); ++i)
    {
        g.setColour(i == 3 && session.recording() ? Palette::recording : Palette::line);
        g.drawRoundedRectangle(footerLabels[i].getBounds().toFloat().reduced(.5f), 99, 1);
    }
}
void MainComponent::resized()
{
    recordView.setBounds(getLocalBounds().withTrimmedBottom(30)); timelineView.setBounds(recordView.timelineBounds());
    const auto lastButton = recordView.markerButton.getBounds();
    audioImporter.setBounds(lastButton.getRight() + 8, lastButton.getY(),
        juce::jmax(0, recordView.getWidth() - lastButton.getRight() - 20), lastButton.getHeight());
    auto row = getLocalBounds().removeFromBottom(30).reduced(12, 4);
    updateButton.setBounds(row.removeFromRight(78)); row.removeFromRight(6);
    aboutButton.setBounds(row.removeFromRight(74)); row.removeFromRight(6);
    retryButton.setBounds(retryButton.isVisible() ? row.removeFromRight(102) : juce::Rectangle<int>());
    row.removeFromRight(10);
    if (footerWidthsStale) // text widths are measured when a footer string changed, not on every 33 ms refresh
    {
        for (unsigned i = 0; i < footerWidths.size(); ++i) // the camera pills hold "1080p 29.97 fps 입력 / 프로젝트 30 fps"
            footerWidths[i] = juce::jlimit(56, i == 0 ? 340 : i < 3 ? 280 : 220, juce::roundToInt(juce::GlyphArrangement::getStringWidth(footerLabels[i].getFont(), footerLabels[i].getText())) + 20);
        footerWidthsStale = false;
    }
    int total = 0; for (const auto width : footerWidths) total += width;
    const auto scale = juce::jmin(1.0, double(juce::jmax(0, row.getWidth() - 24)) / juce::jmax(1, total));
    for (unsigned i = 0; i < footerWidths.size(); ++i)
    { footerLabels[i].setBounds(row.removeFromLeft(int(footerWidths[i] * scale))); if (i + 1 < footerWidths.size()) row.removeFromLeft(8); }
}
void MainComponent::showError(const juce::String& message, NoticeKind kind) { banner = message; bannerKind = kind; refreshPending = true; }
void MainComponent::showUnhandledException(const juce::File& report)
{
    exceptionBanner = report == juce::File() ? ko("예상치 못한 오류가 발생했으며 오류 기록을 저장하지 못했습니다.")
        : ko("예상치 못한 오류가 기록됐습니다: ") + report.getFileName();
    if (session.recording() || session.lifecycleState()->captureBusy()
        || session.takeController().state() == TakeController::State::finalizing)
        exceptionBanner += ko(" 녹화를 정지하고 프로젝트를 저장하세요");
    refreshPending = true;
}
void MainComponent::setTimeline(bool on)
{ timeline = on; session.enterTimeline(on); timelineView.setVisible(on); refresh(); }
bool MainComponent::canImportAudio() const
{
    return !closeAction && !importBusy() && !fileWork.valid() && !session.busy()
        && !document.isRecordingStructureLocked() && !session.lifecycleState()->captureBusy()
        && session.lifecycleState()->acceptsCommands()
        && !(session.lifecycleState()->snapshot() & (RecorderLifecycle::fileWork | RecorderLifecycle::recording
            | RecorderLifecycle::finalizing | RecorderLifecycle::dubbing | RecorderLifecycle::exporting | RecorderLifecycle::recovering))
        && !(settingsWindow && settingsWindow->isVisible()) && !(exportDialog && exportDialog->previewActive());
}
void MainComponent::importAudio(const juce::File& file)
{
    if (!canImportAudio()) { showError(ko("녹화·마무리와 파일 작업이 끝난 뒤 오디오를 불러오세요."), NoticeKind::information); return; }
    if (document.getFile() == juce::File()) { showError(ko("먼저 프로젝트 > 새 프로젝트에서 저장할 폴더를 선택하세요."), NoticeKind::information); return; }
    const auto at = timeline ? session.playhead() : document.getProject().activeTimelineEnd();
    importPlacement = (timeline ? ko(" · 요청 시 재생헤드 ") : ko(" · 요청 시 타임라인 끝 "))
        + juce::String(double(at) / document.getProject().Fs, 3) + ko("초에 배치");
    if (!session.lifecycleState()->begin(RecorderLifecycle::fileWork)) return;
    importStarting = true; publishLifecycle();
    session.pause(); // capture the insertion sample first, then pause while the file is prepared
    audioImporter.setImportContext(document.getFile().getParentDirectory(), at);
    audioImporter.setRecordingActive(false);
    try { if (file == juce::File()) audioImporter.chooseFile(); else audioImporter.importFile(file); }
    catch (const std::exception& e) { audioImporter.shutdown(); showError(ko("오디오 불러오기를 시작하지 못했습니다. ") + juce::String::fromUTF8(e.what())); }
    importStarting = false; audioImporter.setVisible(importBusy()); publishLifecycle(); refresh();
}
bool MainComponent::isInterestedInFileDrag(const juce::StringArray& files)
{ return !files.isEmpty(); } // also receive unsupported drops so the user gets a reason
void MainComponent::filesDropped(const juce::StringArray& files, int, int)
{
    if (files.size() != 1) { showError(ko("오디오 파일은 한 번에 하나씩 끌어다 놓으세요."), NoticeKind::information); return; }
    const juce::File file(files[0]);
    if (!file.hasFileExtension("wav;wave;mp3;m4a;aac;m4b;mp4;wma"))
    { showError(ko("지원하지 않는 오디오 형식입니다. WAV · MP3 · M4A · AAC 파일을 선택하세요.")); return; }
    importAudio(file);
}
void MainComponent::recordClicked()
{ if (fileWork.valid() || importBusy() || closeAction || (settingsWindow && settingsWindow->isVisible()) || (exportDialog && exportDialog->previewActive())) return; if (exportDialog && !exportDialog->beforeRecording([this] { recordClicked(); })) return; const auto r = session.record(); if (r.failed()) showError(r.getErrorMessage()); else banner.clear(); publishLifecycle(); refreshPending = true; }
void MainComponent::stopClicked()
{
    lastStopButtonQpc = qpcNow(); timelineView.lastClipPaintQpc = 0; timelineView.lastPaintedTake.clear();
    const auto r = session.stopRecording(); if (r.failed()) showError(r.getErrorMessage());
    else { setTimeline(true); timelineView.reveal(session.takeController().placementSample()); }
    refreshPending = true;
}
void MainComponent::latestClicked() { setTimeline(true); session.play(true); timelineView.reveal(session.takeController().placementSample()); refresh(); }
void MainComponent::refresh()
{
    auto ui = mapUiState(document.getProject(), settings.get(), session.takeController().state(), document.isRecordingStructureLocked(), session.configuring() || fileWork.valid() || importBusy(), session.playbackDeviceReady(), session.cameraReady(0));
    ui.canRecord = !fileWork.valid() && !importBusy() && session.readyToRecord();
    audioImporter.setRecordingActive(session.recording() || document.isRecordingStructureLocked()
        || (session.lifecycleState()->snapshot() & RecorderLifecycle::finalizing));
    recordView.importButton.setEnabled(canImportAudio());
    recordView.importButton.setTooltip(ko("WAV · MP3 · M4A · AAC / 모노 · 스테레오 · 타임라인: 요청 시 재생헤드, 녹화 화면: 타임라인 끝"));
    const auto& take = session.takeController();
    ui.cameraRecording = {take.cameraRecording(0), take.cameraRecording(1)};
    const auto takeWarning = take.state() == TakeController::State::done ? juce::String() : take.warning();
    const bool needsReopen = session.audioNeedsReopen();
    const auto audioFault = session.configuring() || closeAction ? RecorderAudioEngine::Error::none : session.audioEngine().error();
    using E = RecorderAudioEngine::Error;
    const auto originalFailure = audioFault == E::writeFailed ? recorderFaultText(RecorderFault::storageWrite)
        : audioFault == E::rawOverflow || audioFault == E::pcmOverflow ? recorderFaultText(RecorderFault::audioOverflow)
        : audioFault == E::sampleRateChanged ? recorderFaultText(RecorderFault::audioRateChanged)
        : audioFault == E::asioReset ? recorderFaultText(RecorderFault::audioReset)
        : audioFault != E::none && audioFault != E::cancelled ? recorderFaultText(RecorderFault::audioInput) : juce::String();
    auto message = originalFailure.isNotEmpty() ? originalFailure : document.getError().isNotEmpty() ? recorderFaultText(RecorderFault::save) + " " + document.getError()
        : session.error.isNotEmpty() ? session.error : banner.isNotEmpty() ? banner : session.notice.isNotEmpty() ? session.notice
        : takeWarning.isNotEmpty() ? takeWarning : document.getRecoveryMessage();
    const auto messageKind = originalFailure.isNotEmpty() || needsReopen || document.getError().isNotEmpty() || session.error.isNotEmpty() || exceptionBanner.isNotEmpty()
        ? NoticeKind::failure : banner.isNotEmpty() ? bannerKind
        : session.notice.isNotEmpty() ? NoticeKind::information
        : takeWarning.isNotEmpty() ? (take.state() == TakeController::State::partialFailure ? NoticeKind::failure : NoticeKind::information)
        : document.getRecoveryMessage().isNotEmpty() ? NoticeKind::success : NoticeKind::information;
    const auto delayed = recorderFaultText(RecorderFault::processingDelay);
    if (needsReopen && !closeAction && originalFailure.isEmpty())
        message = ko("ASIO 장치를 다시 연결하세요.") + " " + ko("설정에서 적용을 누르세요.")
            + (message.isEmpty() ? juce::String() : ko(" · ") + message);
    if (document.getFile() == juce::File() && !closeAction)
        message = ko("프로젝트 > 새 프로젝트에서 저장할 폴더를 선택하세요.")
            + (message.isNotEmpty() ? ko(" · ") + message : juce::String());
    if (exceptionBanner.isNotEmpty()) message = exceptionBanner + (message.isNotEmpty() ? ko(" · ") + message : juce::String());
    if (session.notice == delayed && !message.contains(delayed)) message = delayed + " · " + message;
    const auto takeStatus = take.statusText();
    const bool showDocument = take.state() == TakeController::State::idle
        || (take.state() == TakeController::State::done && (document.isDirty() || document.getError().isNotEmpty() || fileWork.valid()));
    const auto status = importBusy() ? ko("오디오 불러오는 중") : !showDocument ? takeStatus
        : fileWork.valid() ? ko("저장 중") : document.getStatusText();
    const auto& device = session.deviceInfo();
    const juce::String footerText[] = {
        needsReopen || device.name.isEmpty() ? ko("ASIO · 장치 연결 안 됨") : ko("ASIO · ") + device.name + ko(" · ")
            + juce::String(double(device.sampleRate) / 1000, device.sampleRate % 1000 ? 1 : 0) + ko(" kHz · ") + juce::String(device.bufferFrames),
        session.cameraCaption(0), session.cameraCaption(1), ui.live ? ko("녹화 중") : takeStatus};
    bool footerChanged = footerLive != session.recording(); footerLive = session.recording(); // the state pill outline follows the recording state
    for (unsigned i = 0; i < footerLabels.size(); ++i)
    {
        if (footerLabels[i].getText() == footerText[i]) continue;
        footerLabels[i].setText(footerText[i], juce::dontSendNotification); footerLabels[i].setTooltip(footerText[i]); footerChanged = true;
    }
    const auto stateColour = ui.live ? Palette::recording : Palette::text;
    if (footerLabels[3].findColour(juce::Label::textColourId) != stateColour) { footerLabels[3].setColour(juce::Label::textColourId, stateColour); footerChanged = true; }
    if (footerChanged) { footerWidthsStale = true; repaint(getLocalBounds().removeFromBottom(30)); } // static footer: no repaint or width measurement per 33 ms refresh
    recordView.update(ui, document.getProject(), settings.get(), status, message, session.elapsed(), remainingBytes, timeline, messageKind);
    const auto& shortcuts = settings.get().shortcuts;
    recordView.startButton.setTooltip(ko("녹화 시작 · ") + shortcuts[RecorderCommand::recordStart]);
    recordView.stopButton.setTooltip(ko("녹화 정지 · ") + shortcuts[RecorderCommand::recordStop]);
    recordView.markerButton.setTooltip(ko("마커 추가 · ") + shortcuts[RecorderCommand::marker]);
    timelineView.setShortcuts(shortcuts);
    timelineView.transport.play.setTooltip(ko("재생 / 정지 · ") + shortcuts[RecorderCommand::playStop]);
    retryButton.setButtonText(closeAction ? ko("저장 재시도") : ko("마무리 재시도"));
    retryButton.setVisible((message.contains(ko("MP4 마무리 실패")) || take.state() == TakeController::State::partialFailure || (closeAction && closeCommitRequested)) && !session.busy() && !fileWork.valid());
    if (closeAction) { recordView.setEnabled(false); timelineView.setEnabled(false); }
    if (settingsWindow) settingsWindow->getContentComponent()->setEnabled(!session.recording()); // edits made while applying are queued
    if (audioPanel) audioPanel->setBusy(session.configuring(), needsReopen);
    for (unsigned i = 0; i < 2; ++i)
    {
        const bool enabled = settings.get().cameraEnabled[i]; bool hasPlayback = false;
        if (session.showingPlayback()) for (const auto& track : document.getProject().tracks) if (track.kind == (i ? TrackKind::cam2 : TrackKind::cam1) && !track.clips.items().empty()) hasPlayback = true;
        const auto camera = session.cameraStatus(i);
        auto placeholder = ko("카메라 연결 준비 전");
        if (!enabled && !hasPlayback) placeholder = ko(i ? "캠2 사용 안 함 · 설정에서 연결" : "사용 안 함");
        else if (session.showingPlayback()) placeholder = ko("영상 없음");
        else if (camera == CameraSlotStatus::disconnected) placeholder = ko(i ? "캠2 연결 끊김" : "캠1 연결 안 됨 · 설정에서 연결");
        else if (camera == CameraSlotStatus::missing && !session.configuring() && settings.get().cameraDeviceIds[i].isNotEmpty())
            placeholder = ko("저장된 카메라 · 연결 안 됨");
        recordView.setCamera(i, session.cameraCaption(i), placeholder, session.showingPlayback() ? hasPlayback : camera == CameraSlotStatus::ready);
    }
    if (!session.configuring() && !closeAction) recordView.updateMeters(session.audioEngine().inputPeaks());
    timelineView.setRecordingPreview(ui.live, take.placementSample(), session.elapsed(),
        {ui.cameraRecording, ui.live ? session.audioEngine().armedMicrophones() : std::vector<unsigned>{}}, settings.get());
    timelineView.refresh(ui.structureLocked, session.recording() ? session.takeController().placementSample() + session.elapsed() : session.playhead(), takeStatus == ko("대기") ? juce::String() : takeStatus);
    timelineView.transport.setState(ui.canTransport, ui.canPlay && !session.playing(), session.playhead(), document.getProject().Fs);
    timelineView.setVisible(timeline); resized(); refreshPending = false;
}
bool MainComponent::keyPressed(const juce::KeyPress& key, juce::Component* origin)
{ return routeShortcut(key, origin); }
bool MainComponent::routeShortcut(const juce::KeyPress& key, juce::Component* origin)
{
    if (!ownsShortcutOrigin(origin) || shortcutTextFocus(origin) || markerWindow) return false;
    // Capture buttons carry the command's accessibility title. Other settings
    // controls (including Reset) still route Stop; focused capture buttons own keys.
    if (auto* panel = origin->findParentComponentOfClass<ShortcutSettingsPanel>())
        for (auto* control = origin; control && control != panel; control = control->getParentComponent())
            for (std::size_t i = 0; i < RecorderShortcuts::count; ++i)
                if (control->getTitle() == RecorderShortcuts::name(RecorderCommand(i))) return false;
    const auto command = shortcutCommand(settings.get().shortcuts, key, origin, session.recording()); if (!command) return false;
    // Stop remains available from every owned window even during settings/close.
    // Other settings-window commands are suspended; export preview owns ASIO output.
    if (*command != RecorderCommand::recordStop
        && (closeAction || !session.lifecycleState()->acceptsCommands() || (settingsWindow && settingsWindow->isVisible()))) return false;
    if (*command != RecorderCommand::recordStop && (importBusy() || (exportDialog && exportDialog->previewActive()))) return false;
    if (heldShortcut == key) return true;
    heldShortcut = key;
    switch (*command)
    {
        case RecorderCommand::recordStart: if (recordView.startButton.isEnabled()) recordClicked(); break;
        case RecorderCommand::recordStop: if (session.recording()) stopClicked(); break;
        case RecorderCommand::playStop:
            if (!session.recording() && !fileWork.valid()) { if (session.playing()) session.stopPlayback(); else { if (!timeline) setTimeline(true); session.play(); } } break;
        case RecorderCommand::split: if (timeline && !fileWork.valid() && timelineView.edits.enabled(TimelineAction::split)) timelineView.invoke(TimelineAction::split); break;
        case RecorderCommand::marker: promptMarker(); break;
        case RecorderCommand::saveProject: if (!session.busy() && !fileWork.valid()) saveProject(); break; // same path as the File menu
        default: break;
    }
    refreshPending = true; return true;
}
bool MainComponent::keyStateChanged(bool, juce::Component*)
{ if (!heldShortcut.isCurrentlyDown()) heldShortcut = {}; return false; }
void MainComponent::globalFocusChanged(juce::Component* focus)
{
    if (shortcutFocus) shortcutFocus->removeKeyListener(this);
    shortcutFocus = nullptr;
    if (!heldShortcut.isCurrentlyDown()) heldShortcut = {};
    // Listen before the focused widget consumes keys such as Space/arrow keys.
    // Owned top-level windows need the same listener before their widgets consume input.
    if (focus && focus != this && ownsShortcutOrigin(focus)) { shortcutFocus = focus; focus->addKeyListener(this); }
}
bool MainComponent::ownsShortcutOrigin(const juce::Component* origin) const
{
    if (!origin) return false;
    const auto inWindow = [origin](const auto& window) { return window && (origin == window.get() || window->isParentOf(origin)); };
    return origin == this || isParentOf(origin) || inWindow(settingsWindow) || inWindow(projectWindow)
        || (markerWindow && (origin == markerWindow.getComponent() || markerWindow->isParentOf(origin)))
        || (exportDialog && exportDialog->ownsShortcutOrigin(origin));
}
void MainComponent::persistSettings()
{
    settingsPending = true;
    if (settingsWork.valid()) return;
    settingsPending = false;
    try { if (beforeWorkerStart) beforeWorkerStart("settings"); settingsWork = settings.save(); }
    catch (const std::exception& e) { settingsFailed(juce::String::fromUTF8(e.what())); }
    catch (...) { settingsFailed(ko("알 수 없는 설정 저장 오류")); }
}
void MainComponent::settingsFailed(const juce::String& reason)
{ settingsPending = false; showError(ko("설정을 저장할 수 없습니다. ") + reason); closeCommitRequested = bool(closeAction); publishLifecycle(); }
bool MainComponent::startFileWork(FileResult context, std::function<FileResult()> work)
{
    pendingFile = std::move(context);
    try { if (beforeWorkerStart) beforeWorkerStart("file"); fileWork = std::async(std::launch::async, std::move(work)); publishLifecycle(); return true; }
    catch (const std::exception& e) { showError(ko("파일 작업을 시작할 수 없습니다. ") + juce::String::fromUTF8(e.what())); }
    catch (...) { showError(ko("파일 작업을 시작할 수 없습니다. 알 수 없는 오류")); }
    session.lifecycleState()->end(RecorderLifecycle::recovering);
    pendingFile = {}; afterSave = {}; closeCommitRequested = bool(closeAction); publishLifecycle(); return false;
}
MainComponent::FileResult MainComponent::collectFileWork()
{
    auto result = std::move(pendingFile); pendingFile = {};
    try { return fileWork.get(); }
    catch (const std::exception& e) { result.result = juce::Result::fail(juce::String::fromUTF8(e.what())); }
    catch (...) { result.result = juce::Result::fail(ko("알 수 없는 파일 작업 오류")); }
    result.recovered = true; // a failed worker must not start recovery on incomplete metadata
    return result;
}
void MainComponent::requestClose(std::function<void()> action)
{
    if (closeAction) return;
    closeAction = std::move(action); closeCommitRequested = false;
    dismissMarkerPrompt(); promptAfterStartupOpen = false;
    persistSettings();
    afterSave = {}; chooser.reset(); recordView.setEnabled(false); timelineView.setEnabled(false);
    audioImporter.cancelImport();
    if (settingsWindow) settingsWindow->setVisible(false); if (projectWindow) projectWindow->setVisible(false);
    session.requestShutdown(); publishLifecycle(); refreshPending = true; continueClose();
}
void MainComponent::continueClose()
{
    if (!closeAction || fileWork.valid() || importBusy() || !session.readyForShutdownCommit() || settingsWork.valid()) return;
    if (closeCommitRequested) return; // a failed save waits for the explicit retry action
    if (document.isDirty() && document.getFile() != juce::File()) { saveProject(); closeCommitRequested = true; return; }
    if (document.isDirty() && document.getFile() == juce::File() && document.getProject().activeTimelineEnd() > 0)
    { showError(recorderFaultText(RecorderFault::save)); return; }
    session.releaseForShutdown(); if (!session.shutdownComplete()) return;
    auto action = std::move(closeAction); closeAction = {}; action();
}
void MainComponent::timerCallback()
{
    if (powerMonitor.poll() && !closeAction && devicesEnabled) session.resumeFromSleep();
    session.setHosts(recordView.nativeHosts()); session.tick();
    // Updates: a quiet check 20 s after launch and then once a day, only while nothing is recording/exporting.
    if (!demo && !closeAction && RecorderUpdater::isAvailable() && !session.busy() && session.lifecycleState()->canShutdown())
    {
        const auto t = juce::Time::getCurrentTime();
        if ((t - launchedAt).inSeconds() >= 20.0 && (lastQuietCheck == juce::Time() || (t - lastQuietCheck).inHours() >= 24.0))
        { lastQuietCheck = t; RecorderUpdater::checkQuietly(); }
    }
    if (completed(fileWork))
    {
        auto r = collectFileWork();
        if (r.opening && !r.recovered && !closeAction)
        {
            session.lifecycleState()->set(RecorderLifecycle::recovering, true);
            session.lifecycleState()->invalidate();
            banner.clear(); // A scan alone does not mean that anything needed recovery.
            startFileWork(r, [r]() mutable
            {
                RecoveryReport recovered; r.result = RecoveryScanner().run(r.file.getParentDirectory(), recovered); r.recovered = true;
                if (r.result.wasOk())
                {
                    r.loaded = std::move(recovered.project); r.info = recovered.checkpointInfo;
                    const bool repaired = recovered.usedBackup || recovered.replayedEdits || recovered.registryCommits
                        || recovered.changedTakes || recovered.addedClips || recovered.ignoredEditTail || recovered.ignoredTakeTail
                        || recovered.checkpoint.isAChildOf(r.file.getParentDirectory().getChildFile("recovery"));
                    r.info.recoveryMessage = repaired ? recorderFaultText(RecorderFault::recovery) : juce::String();
                }
                return r;
            });
            publishLifecycle(); return;
        }
        session.lifecycleState()->end(RecorderLifecycle::recovering);
        if (r.opening && closeAction) { publishLifecycle(); continueClose(); return; }
        if (r.result.wasOk())
        {
            if (r.opening)
            {
                const auto result = document.adopt(std::move(r.loaded), r.file, r.info);
                if (result.failed()) showError(result.getErrorMessage());
                else { timelineView.clearCaches(); session.projectChanged(); banner.clear(); setTimeline(false); }
            }
            else { document.checkpointFinished(r.written, r.file, r.result); closeCommitRequested = false; }
            settings.rememberProject(r.file); persistSettings();
            if (afterSave) { auto action = std::move(afterSave); afterSave = {}; action(); }
        }
        else
        {
            if (r.written) document.checkpointFinished(r.written, r.file, r.result); showError(recorderFaultText(RecorderFault::save) + " " + r.result.getErrorMessage()); afterSave = {}; closeCommitRequested = bool(closeAction);
        }
        if (r.opening && promptAfterStartupOpen)
        {
            promptAfterStartupOpen = false;
            if (document.getFile() == juce::File()) newProjectDialog();
        }
        if (r.opening && !closeAction) connectDevicesFromSettings();
        refreshPending = true;
    }
    if (completed(settingsWork))
    {
        try
        {
            const auto r = settingsWork.get(); if (r.failed()) settingsFailed(r.getErrorMessage());
            else if (settingsPending) persistSettings();
        }
        catch (const std::exception& e) { settingsFailed(juce::String::fromUTF8(e.what())); }
        catch (...) { settingsFailed(ko("알 수 없는 설정 저장 오류")); }
    }
    if (completed(spaceWork))
    {
        try { const auto bytes = spaceWork.get(); if (spaceGeneration == session.lifecycleState()->generation()) remainingBytes = bytes; }
        catch (...) { remainingBytes = -1; showError(ko("남은 저장 공간을 확인할 수 없습니다.")); }
    }
    const auto now = juce::Time::getMillisecondCounter();
    if (!heldShortcut.isCurrentlyDown()) heldShortcut = {};
    if (now - lastSpace >= 5000 && !spaceWork.valid() && document.getFile() != juce::File())
    {
        lastSpace = now; spaceGeneration = session.lifecycleState()->generation(); const auto path = document.getFile().getParentDirectory();
        try { spaceWork = std::async(std::launch::async, [path] { return path.getBytesFreeOnVolume(); }); }
        catch (...) { remainingBytes = -1; showError(ko("남은 저장 공간 확인을 시작할 수 없습니다.")); }
    }
    const bool displayDue = !lastUi || now - lastUi >= 33;
    if (displayDue) lastUi = !lastUi ? now : lastUi + (now - lastUi) / 33 * 33;
    if (refreshPending || displayDue) refresh();
    if (demo) demoTick();
    publishLifecycle();
    continueClose();
}
void MainComponent::publishLifecycle()
{
    auto state = session.lifecycleState();
    state->set(RecorderLifecycle::unsaved, document.hasUnsavedWork());
    state->set(RecorderLifecycle::fileWork, fileWork.valid() || importBusy() || settingsWork.valid() || settingsPending);
}
juce::String MainComponent::updateBlockedText(std::uint32_t flags, bool captureBusy)
{
    using L = RecorderLifecycle;
    juce::StringArray busy;
    if (flags & L::recording) busy.add(ko("녹화"));
    if (flags & L::dubbing) busy.add(ko("더빙"));
    if (flags & L::exporting) busy.add(ko("내보내기"));
    if (flags & L::recovering) busy.add(ko("복구"));
    if (flags & L::finalizing) busy.add(ko("테이크 마무리"));
    if (flags & L::fileWork) busy.add(ko("저장"));
    if (flags & L::configuring) busy.add(ko("장치 연결"));
    if (flags & L::closing) busy.add(ko("종료"));
    if (captureBusy) busy.add(ko("오디오 장치 사용"));
    const bool unsaved = (flags & L::unsaved) != 0;
    if (busy.isEmpty() && unsaved) return ko("프로젝트에 저장하지 않은 변경이 있습니다. 저장한 뒤 업데이트하세요.");
    if (busy.isEmpty()) return recorderFaultText(RecorderFault::updateBusy);
    return ko("업데이트 전에 먼저 끝내야 합니다: ") + busy.joinIntoString(ko(", "))
        + (unsaved ? ko(" · 저장하지 않은 변경도 저장하세요.") : ko(". 끝난 뒤 다시 시도하세요."));
}
void MainComponent::updateShutdownBlocked()
{
    const auto state = session.lifecycleState();
    showError(updateBlockedText(state->snapshot(), state->captureBusy()), NoticeKind::information);
}
void MainComponent::updateShutdownRequested()
{
    publishLifecycle(); if (!session.lifecycleState()->canShutdown()) { updateShutdownBlocked(); return; }
    if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit();
}
void MainComponent::checkForUpdates()
{
    publishLifecycle(); if (!session.lifecycleState()->canShutdown()) { updateShutdownBlocked(); return; }
    if (!RecorderUpdater::isAvailable()) { showError(ko("공개 업데이트 설정이 준비되지 않았습니다."), NoticeKind::information); return; }
    RecorderUpdater::checkForUpdatesWithUI();
}
void MainComponent::retryFinalization()
{
    if (session.busy() || fileWork.valid() || importBusy() || document.getFile() == juce::File() || closeAction) return;
    session.stopPlayback(); session.lifecycleState()->invalidate();
    const auto path = document.getFile();
    FileResult context; context.opening = true; context.file = path;
    startFileWork(context, [context] { return context; });
    publishLifecycle();
}
}
