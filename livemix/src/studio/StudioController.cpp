#include "StudioController.h"
#include "StudioAudio.h"
#include "StudioImport.h"
#include "../LiveMixSettings.h"
#include "../Localisation.h"
#include "../MixDocument.h"

#include <map>
#include <set>
#include <thread>
#include <tuple>

namespace gocue::livemix::studio
{
namespace
{
auto fields (const Clip& c)
{
    return std::tie (c.id, c.file, c.fileChannels, c.fileLength, c.sourceStart, c.length, c.position, c.fadeIn, c.fadeOut, c.name);
}
auto fields (const Track& t)
{
    return std::tie (t.id, t.channelId, t.deviceInputFirst, t.duplicateNumber, t.partner, t.name, t.stereo, t.hasChannel,
                     t.solo, t.mute, t.height);
}
bool sameTracks (const Session& a, const Session& b)
{
    return std::equal (a.tracks.begin(), a.tracks.end(), b.tracks.begin(), b.tracks.end(), [] (const Track& x, const Track& y)
    {
        return fields (x) == fields (y) && std::equal (x.clips.begin(), x.clips.end(), y.clips.begin(), y.clips.end(),
            [] (const Clip& l, const Clip& r) { return fields (l) == fields (r); });
    });
}
bool sameContents (const Session& a, const Session& b)
{
    if (a.rateEstablished != b.rateEstablished || (a.rateEstablished && a.sampleRate != b.sampleRate)) return false;
    return a.markers == b.markers && sameTracks (a, b);
}

using TakePaths = std::map<juce::File, juce::File>;
const auto recordingName = juce::String::fromUTF8 ("레코딩");
const auto workingPrefix = recordingName + "_";
constexpr int backupIntervalMs = 3 * 60 * 1000;

juce::File datedFolder (const juce::File& parent)
{
    return parent.getNonexistentChildFile (workingPrefix + juce::Time::getCurrentTime().formatted ("%Y-%m-%d_%H-%M-%S"), {}, true);
}

bool moveTakeFile (const juce::File& from, const juce::File& to)
{
    if (! from.moveFileTo (to)) return false;
    // On Windows a cross-volume move may finish copying but leave the source if deletion was denied.
    return ! from.existsAsFile() || from.deleteFile();
}

bool isWorkFolderTake (const juce::File& file)
{
    const auto folder = file.getParentDirectory();
    if (folder.getFileName() != "Audio Files") return false;
    const auto name = folder.getParentDirectory().getFileName().upToFirstOccurrenceOf ("(", false, false);
    return name.startsWith (workingPrefix)
        && name.substring (workingPrefix.length()).replaceCharacters ("123456789", "000000000") == "0000-00-00_00-00-00";
}

juce::Result transferTakes (const std::set<juce::File>& files, const juce::File& source, const juce::File& destination,
                            bool move, TakePaths& transferred)
{
    for (const auto& file : files)
    {
        // Deleted outside LiveMix: nothing to carry. Its regions keep the path and stay silent, as when the session opens.
        if (! file.existsAsFile()) continue;
        const bool inDestination = file.isAChildOf (destination);
        if (inDestination && file.existsAsFile()) continue;
        // Earlier session files can refer back to a take restored from the original recording work folder.
        if (! inDestination && ! file.isAChildOf (source) && (move || ! isWorkFolderTake (file))) continue;

        const auto target = audio::availableCopy (destination, file.getFileNameWithoutExtension(), file.getFileExtension(), files);
        if (! file.existsAsFile() || destination.createDirectory().failed()
            || ! (move ? moveTakeFile (file, target) : file.copyFileTo (target)))
        {
            if (file.existsAsFile()) target.deleteFile();
            return juce::Result::fail (move ? trf ("테이크 파일을 옮길 수 없습니다. {0}", file.getFullPathName())
                                            : trf ("테이크 파일을 복사할 수 없습니다. {0}", file.getFullPathName()));
        }
        transferred.emplace (file, target);
    }
    return juce::Result::ok();
}

void removeEmptyDirectory (const juce::File& directory)
{
    if (directory.isDirectory()) directory.deleteFile(); // Non-recursive, including for hidden files.
}
}

struct StudioController::Impl : private juce::ChangeListener, juce::Timer
{
    Impl (StudioController& c, StudioEngine& e, MixDocument& d, LiveMixSettings& prefs)
        : owner (c), engine (e), doc (d), settings (prefs) { engine.deviceChanges.addChangeListener (this); }
    ~Impl() override
    {
        if (directory) directory->partnerChanges.removeChangeListener (this);
        engine.deviceChanges.removeChangeListener (this);
    }
    void changed() { if (owner.onChanged) owner.onChanged(); }
    void setCursor (Frames at)
    {
        session.playhead = selection.start = selection.end = std::max<Frames> (0, at);
        changed();
    }
    void timerCallback() override { owner.backupIfChanged (juce::Time::getCurrentTime()); }
    void publish()
    {
        auto& ids = selection.tracks;
        ids.erase (std::remove_if (ids.begin(), ids.end(), [&] (const auto& id) { return ! session.findTrack (id); }), ids.end());
        if (engine.deviceRate() > 0)   // a device being reopened reports no inputs until it starts again
        {
            const auto activeInputs = engine.activeDeviceInputs();
            for (auto& t : session.tracks)
                if (t.kind() == TrackKind::deviceInput && ! t.hasRecordingInput (activeInputs)) t.recArm = false;
        }
        engine.setSession (session);
        changed();
    }
    bool followDeviceRate()
    {
        if (takeStarted || session.rateEstablished) return false;
        const auto rate = importing ? importing->getSampleRate() : engine.deviceRate();
        if (rate <= 0 || rate == session.sampleRate) return false;
        const auto convert = [ratio = rate / session.sampleRate] (Frames frames)
        {
            const auto scaled = static_cast<double> (frames) * ratio;
            return scaled >= static_cast<double> (std::numeric_limits<Frames>::max())
                ? std::numeric_limits<Frames>::max() : static_cast<Frames> (std::llround (scaled));
        };
        // Keep the saved state and undo/redo in the same units. Restoring an old rate during
        // playback would otherwise convert the live transport origin a second time.
        const auto convertPositions = [&, oldRate = session.sampleRate] (Session& s)
        {
            if (s.rateEstablished || s.sampleRate != oldRate) return;
            s.playhead = convert (s.playhead);
            for (auto& marker : s.markers) marker.position = convert (marker.position);
            s.sampleRate = rate;
        };
        convertPositions (session);
        convertPositions (saved);
        for (auto* stack : { &history.undoStack, &history.redoStack })
            for (auto& snapshot : *stack) convertPositions (snapshot);
        selection.start = convert (selection.start);
        selection.end = convert (selection.end);
        if (transportStarted) origin = convert (origin);
        return true;
    }
    void changeListenerCallback (juce::ChangeBroadcaster* source) override
    {
        if (directory && source == &directory->partnerChanges)
        {
            if (open) owner.syncPartners();
            return;
        }
        if (transportStarted && ! takeStarted && ! engine.isPlaying()) owner.stop();
        else
        {
            followDeviceRate();
            publish();   // a different device can have other inputs at the same rate
        }
    }
    std::vector<ChannelInfo> channels() const
    {
        std::vector<ChannelInfo> info;
        for (const auto& c : doc.getSession().channels) info.push_back ({ c.id, c.name, c.stereo });
        return info;
    }
    bool sync()
    {
        const bool rateChanged = followDeviceRate();
        return syncTracks (session, channels()) || rateChanged;
    }
    struct PartnerRuntime
    {
        PartnerTrackState state;
        std::uint64_t connection = 0, requestId = 0;
    };
    void attach (PartnerDirectory* next)
    {
        cancelAll();
        if (directory) directory->partnerChanges.removeChangeListener (this);
        directory = next;
        links.clear();
        partners.clear();
        if (directory) directory->partnerChanges.addChangeListener (this);
    }
    void cancel (PartnerRuntime& p)
    {
        const auto number = std::exchange (p.requestId, 0);
        p.state.armRequested = p.state.armed = p.state.readyToRecord = false;
        if (directory && number) directory->stop (p.state.participantId, number);
    }
    void cancelAll()
    {
        engine.setPartnerInputs (nullptr, {});
        for (auto& [id, p] : partners)
        {
            cancel (p);
            if (auto* t = session.findTrack (id)) t->recArm = false;
            if (gesture)
                if (auto* t = gesture->findTrack (id)) t->recArm = false;
        }
    }
    // New rows are not undo steps. Keep their original UUIDs across edits predating
    // the connection, including while a drag preview is based on an older snapshot.
    void rememberPartner (const Track& t)
    {
        const auto append = [&] (Session& snapshot)
        {
            int count = 0;
            for (const auto& other : snapshot.tracks)
                if (other.partner)
                {
                    if (other.partner->nickname == t.partner->nickname && other.partner->ordinal == t.partner->ordinal) return;
                    ++count;
                }
            if (count < Session::maxPartnerTracks) snapshot.tracks.push_back (t);
        };
        if (gesture) append (*gesture);
        for (auto* stack : { &history.undoStack, &history.redoStack })
            for (auto& snapshot : *stack) append (snapshot);
    }
    bool refreshPartners()
    {
        const auto before = session.tracks.size();
        const bool edited = syncPartnerTracks (session, directory ? directory->peers() : std::vector<PartnerPeer>(), links);
        for (auto i = before; i < session.tracks.size(); ++i) rememberPartner (session.tracks[i]);

        // Cancel departed, replaced and deleted sources before matching the new occupants.
        for (auto& [id, p] : partners)
        {
            if (! p.state.participantId) continue;
            if (session.findTrack (id) && std::any_of (links.begin(), links.end(), [&] (const auto& l) {
                return l.trackId == id && l.peer.participantId == p.state.participantId && l.peer.connection == p.connection;
            })) continue;
            cancel (p);
            p.state.participantId = 0;
            p.state.status = PartnerStatus::disconnected;
            if (auto* t = session.findTrack (id)) t->recArm = false;
            if (gesture)
                if (auto* t = gesture->findTrack (id)) t->recArm = false;
        }

        PartnerInputs inputs {};
        size_t slot = 0;
        for (const auto& link : links)
        {
            auto* t = session.findTrack (link.trackId);
            if (! t) continue; // deleted or at the limit
            const auto& peer = link.peer;
            auto& p = partners[t->id];
            auto& state = p.state;
            p.connection = peer.connection;
            if (! state.armRequested) state = {};
            state.participantId = peer.participantId;
            state.isWeb = peer.web;
            state.streamEpoch = peer.streamEpoch;
            state.status = peer.support;
            if (state.armRequested)
            {
                if (p.requestId)
                    static_cast<PartnerRequestState&> (state) = directory->state (peer.participantId, p.requestId);
                else
                {
                    state.status = PartnerStatus::requestFailed;
                    state.failure = PartnerFailure::unavailable;
                }
                if (peer.support != PartnerStatus::readyToArm) state.status = peer.support;
                if (state.status == PartnerStatus::receiving && (! state.streamEpoch || state.streamEpoch != peer.streamEpoch))
                    state.status = PartnerStatus::recovering;
                if (state.status == PartnerStatus::disconnected)
                    cancel (p);
                else
                {
                    state.armed = state.readyToRecord = state.status == PartnerStatus::receiving;
                    inputs[slot++] = { t->id, peer.participantId, p.requestId, state.armed ? state.streamEpoch : 0u, t->stereo ? 2 : 1 };
                }
            }
            t->recArm = state.armed;
            if (gesture)
                if (auto* prior = gesture->findTrack (t->id))
                {
                    prior->recArm = t->recArm;
                    prior->partner = t->partner;
                    prior->stereo = t->stereo;
                }
        }
        engine.setPartnerInputs (directory, inputs);
        return edited;
    }
    template <typename F> void visitHistoryAndClipboard (F visit)
    {
        for (auto* stack : { &history.undoStack, &history.redoStack })
            for (auto& snapshot : *stack)
                for (auto& t : snapshot.tracks) visit (t.clips);
        for (auto& row : clipboard.tracks) visit (row);
    }
    // A missing file still belongs to its regions, including any that can be restored or pasted.
    std::set<juce::File> historyFiles()
    {
        std::set<juce::File> files;
        visitHistoryAndClipboard ([&] (const auto& clips) { for (const auto& clip : clips) files.insert (clip.file); });
        if (gesture) audio::collectFiles (*gesture, files);
        return files;
    }
    std::set<juce::File> referencedFiles()
    {
        auto files = historyFiles();
        audio::collectFiles (session, files);
        return files;
    }
    void rememberFile (const juce::File& path)
    {
        file = path;
        if (file != juce::File()) settings.setStudioSessionDirectory (path.getParentDirectory().getFullPathName());
        opened = session;
        if (open) startTimer (backupIntervalMs);
    }
    void reset (Session next, const juce::File& path, const juce::File& backup = {}, std::vector<PartnerLink> initial = {})
    {
        owner.cancelImport();
        cancelAll();
        partners.clear();
        links = std::move (initial);
        engine.clearTakeQuality();
        session = std::move (next);
        backupFile = backup;
        working = {};
        gesture.reset();
        history.clear();
        clipboard = {};
        selection = { session.playhead, session.playhead, {} };
        sync();
        for (auto& t : session.tracks) t.recArm = false;   // every session opens with all ● off (gom 2026-12-10)
        exportFolder = juce::File();
        ++generation;
        if (! session.tracks.empty()) selection.tracks.push_back (session.tracks.front().id);
        saved = session;
        rememberFile (path);
        if (open) refreshPartners();
        publish();
    }
    template <typename F> bool edit (F&& operation)
    {
        if (finishing) owner.stop();
        if (engine.isRecording()) return false;
        auto next = session;
        if (! operation (next)) return false;
        history.push (session);
        session = std::move (next);
        publish();
        return true;
    }
    template <typename F> bool editMarkers (F&& operation)
    {
        Session next;
        next.markers = session.markers;
        if (! operation (next)) return false;
        owner.endGesture();
        history.push (session);
        session.markers = std::move (next.markers);
        changed();  // publishing would rebuild the running playback readers
        return true;
    }
    template <typename F> bool drag (F&& operation)
    {
        if (! gesture) return edit (operation);
        if (engine.isRecording()) return false;
        // Preview the drop against mouse-down. Passing over another take must not erase it.
        auto next = *gesture;
        operation (next);
        if (sameContents (next, session)) return false;
        session = std::move (next);
        publish();
        return true;
    }
    bool restoreHistory (bool undo)
    {
        if (finishing) owner.stop();
        if (engine.isRecording()) return false;
        owner.endGesture();
        auto& stack = undo ? history.undoStack : history.redoStack;
        if (stack.empty()) return false;
        if (importing && stack.back().rateEstablished && stack.back().sampleRate != importing->getSampleRate())
            owner.cancelImport();
        // A mic added since this edit needs its current height too when the snapshot is restored.
        syncTracks (stack.back(), channels());
        if (undo) history.undo (session);
        else history.redo (session);
        if (open) refreshPartners();
        selection.start = selection.end = session.playhead;
        followDeviceRate();
        const auto& previous = (undo ? history.redoStack : history.undoStack).back();
        if (session.markers != previous.markers && session.sampleRate == previous.sampleRate && sameTracks (session, previous))
            changed();
        else
            publish();
        return true;
    }
    void button (const juce::Uuid& id, bool Track::* member, bool on)
    {
        auto* track = session.findTrack (id);
        if (! track || track->*member == on) return;
        history.push (session);
        track->*member = on;
        publish();
    }
    juce::File recordingDirectory() const
    {
        const auto dir = settings.getRecordingOptions().directoryUtf8;
        return dir.empty() ? defaultRecordingDirectory() : juce::File (juce::String::fromUTF8 (dir.c_str()));
    }
    StudioController& owner;
    StudioEngine& engine;
    MixDocument& doc;
    LiveMixSettings& settings;
    PartnerDirectory* directory = nullptr;
    std::vector<PartnerLink> links;
    std::map<juce::Uuid, PartnerRuntime> partners;
    Session session, saved, opened;
    std::map<juce::File, Session> lastBackups;
    Selection selection;
    Clipboard clipboard;
    History history;
    std::optional<Session> gesture;
    juce::File file, backupFile, working;
    juce::File exportFolder;   // where an export of this session went, when not the session's own folder
    bool open = false, transportStarted = false, takeStarted = false, finishing = false;
    Frames origin = 0;
    std::shared_ptr<int> lifetime = std::make_shared<int> (0);
    std::thread exporter;
    std::thread importThread;
    std::shared_ptr<StudioImport> importing;
    std::atomic<bool> cancelling { false };
    bool exporting = false;
    int generation = 0;   // getSessionGeneration()
};

StudioController::StudioController (StudioEngine& e, MixDocument& d, LiveMixSettings& settings)
    : impl (std::make_unique<Impl> (*this, e, d, settings))
{
    e.onTakeInterrupted = [this] (const juce::String& reason)
    {
        stop();
        if (reason.isNotEmpty() && onMessage) onMessage (reason);
    };
    impl->reset ({}, {});
}
StudioController::~StudioController()
{
    onImportProgress = {};
    onChanged = {};
    cancelImport();
    impl->lifetime.reset();
    impl->cancelling = true;
    if (impl->exporter.joinable()) impl->exporter.join();
    impl->engine.onTakeInterrupted = {};
    windowClosed();
}
const Session& StudioController::getSession() const noexcept { return impl->session; }
const Selection& StudioController::getSelection() const noexcept { return impl->selection; }
void StudioController::setSelection (const Selection& sel)
{
    if (impl->finishing) stop();
    impl->selection = sel;
    impl->selection.start = std::max<Frames> (0, sel.start);
    impl->selection.end = std::max (impl->selection.start, sel.end);
    if (! isPlaying()) impl->session.playhead = impl->selection.start;
    impl->changed();
}
Frames StudioController::getPlayhead() const noexcept { return isPlaying() || impl->finishing ? impl->engine.getPosition() : impl->session.playhead; }
void StudioController::setPlayhead (Frames at)
{
    if (impl->finishing) stop();
    if (isPlaying()) return;
    impl->setCursor (at);
}
bool StudioController::locate (Frames at)
{
    if (isRecording() || impl->finishing) return false;
    if (isPlaying())
    {
        at = std::max<Frames> (0, at);
        if (! impl->engine.play (at)) return false;
        impl->origin = at;
    }
    impl->setCursor (at);
    return true;
}
juce::Uuid StudioController::addMarker (Frames at, const juce::String& name)
{
    auto id = juce::Uuid::null();
    impl->editMarkers ([&] (Session& s) { id = Edit::addMarker (s, at, name); return ! id.isNull(); });
    return id;
}
juce::Uuid StudioController::addMarkerAtPlayhead()
{
    return addMarker (getPlayhead());
}
bool StudioController::renameMarker (const juce::Uuid& id, const juce::String& name)
{
    return impl->editMarkers ([&] (Session& s) { return Edit::renameMarker (s, id, name); });
}
bool StudioController::moveMarker (const juce::Uuid& id, Frames at)
{
    return impl->editMarkers ([&] (Session& s) { return Edit::moveMarker (s, id, at); });
}
bool StudioController::removeMarker (const juce::Uuid& id)
{
    return impl->editMarkers ([&] (Session& s) { return Edit::removeMarker (s, id); });
}
/** Where the take being recorded begins: 마커 추출 during a take gives the times it gives once 정지 makes it a region. */
static std::optional<Frames> takeStart (const StudioEngine& engine)
{
    std::optional<Frames> first;
    for (const auto& take : engine.takesInProgress())
        if (! first || take.second.position < *first)
            first = take.second.position;
    return first;
}
juce::String StudioController::getMarkerTimeline() const
{
    return studio::getMarkerTimeline (impl->session, takeStart (impl->engine));
}
juce::Result StudioController::writeMarkerTimeline (const juce::File& file) const
{
    return studio::writeMarkerTimeline (impl->session, file, takeStart (impl->engine));
}
juce::File StudioController::getMarkerTimelineFile() const
{
    return getExportFolder().getChildFile (audio::fileStem (trf ("{0} 타임라인", getDisplayName())) + ".txt");
}
juce::File StudioController::getFile() const { return impl->file; }
juce::File StudioController::getOpenedFile() const { return isFromBackup() ? impl->backupFile : impl->file; }
bool StudioController::hasFile() const noexcept { return impl->file != juce::File(); }
juce::String StudioController::getDisplayName() const { return hasFile() ? impl->file.getFileNameWithoutExtension() : tr ("새 세션"); }
bool StudioController::isDirty() const noexcept { return impl->finishing || isRecording() || ! sameContents (impl->session, impl->saved); }
bool StudioController::isFromBackup() const noexcept { return impl->backupFile != juce::File(); }
void StudioController::newSession() { stop(); impl->reset ({}, {}); }
juce::File StudioController::getSessionChooserDirectory() const
{
    const juce::File last (impl->settings.getStudioSessionDirectory());
    if (last.isDirectory()) return last.getParentDirectory();
    auto folder = impl->recordingDirectory();
    while (! folder.isDirectory() && folder != folder.getParentDirectory()) folder = folder.getParentDirectory();
    return folder;
}
juce::File StudioController::getLastSessionDirectory() const
{
    const juce::File last (impl->settings.getStudioSessionDirectory());
    return last.isDirectory() ? last : getSessionChooserDirectory();
}
juce::Result StudioController::useFolder (const juce::File& folder, bool openExisting)
{
    if (! folder.isDirectory() || ! folder.hasWriteAccess())
        return juce::Result::fail (trf ("녹음 폴더에 쓸 수 없습니다. {0}", folder.getFullPathName()));
    if (! folder.hasReadAccess())
        return juce::Result::fail (trf ("레코딩 세션을 읽을 수 없습니다. {0}", folder.getFullPathName()));
    const auto files = folder.findChildFiles (juce::File::findFiles, false, "*.lmrec");
    if (openExisting && ! files.isEmpty())
    {
        const auto newest = std::max_element (files.begin(), files.end(), [] (const auto& a, const auto& b) {
            return a.getLastModificationTime() < b.getLastModificationTime();
        });
        return open (*newest);
    }
    const auto dest = folder.getNumberOfChildFiles (juce::File::findFilesAndDirectories) == 0 ? folder : datedFolder (folder);
    const auto name = dest.isRoot() || dest.getFileName().isEmpty() ? recordingName : dest.getFileName();
    const auto file = dest.getChildFile (audio::fileStem (name) + Session::fileExtension);
    Session next;
    if (const auto rate = impl->engine.deviceRate(); rate > 0) next.sampleRate = rate;
    syncTracks (next, impl->channels());
    std::vector<PartnerLink> initial;
    if (impl->open && impl->directory) syncPartnerTracks (next, impl->directory->peers(), initial);
    auto result = SessionFile::save (next, file);
    if (result.wasOk()) { stop(); impl->reset (std::move (next), file, {}, std::move (initial)); }
    else if (dest != folder) removeEmptyDirectory (dest);
    return result;
}
juce::Result StudioController::open (const juce::File& file)
{
    Session next;
    juce::File original;
    auto result = SessionFile::load (file, next, &original);
    if (result.wasOk()) { stop(); impl->reset (std::move (next), original, original != file ? file : juce::File()); }
    return result;
}
juce::Result StudioController::save()
{
    if (! hasFile()) return juce::Result::fail (tr ("레코딩 세션을 저장할 파일을 선택해 주세요."));
    return saveAs (impl->file);
}
juce::Result StudioController::saveAs (const juce::File& file)
{
    if (file == juce::File()) return juce::Result::fail (tr ("레코딩 세션을 저장할 파일을 선택해 주세요."));
    stop();
    endGesture();
    const bool move = ! hasFile();
    const auto working = move ? impl->working : impl->file.getParentDirectory();
    const bool changeFolder = working != juce::File() && working != file.getParentDirectory();
    const auto dest = file.getParentDirectory().getChildFile ("Audio Files");
    const bool destExisted = dest.exists();
    TakePaths transferred;
    const auto source = working == juce::File() ? juce::File() : working.getChildFile ("Audio Files");
    auto result = transferTakes (impl->referencedFiles(), source, dest, move, transferred);
    auto next = impl->session;
    const auto remap = [&] (auto& clips)
    {
        for (auto& c : clips)
            if (const auto it = transferred.find (c.file); it != transferred.end()) c.file = it->second;
    };
    if (result.wasOk())
    {
        for (auto& t : next.tracks) remap (t.clips);
        result = SessionFile::save (next, file);
    }
    if (result.failed())
    {
        for (const auto& [original, target] : transferred)
        {
            if (! move) target.deleteFile();
            else if (! moveTakeFile (target, original))
                result = juce::Result::fail (result.getErrorMessage() + "\n"
                    + trf ("테이크 파일을 원래 위치로 되돌릴 수 없습니다. {0}", target.getFullPathName()));
        }
        if (! destExisted) removeEmptyDirectory (dest);
        return result;
    }
    impl->session = std::move (next);
    impl->visitHistoryAndClipboard (remap);
    if (file != impl->file)
    {
        if (changeFolder) cancelImport();
        if (file.getParentDirectory() != impl->file.getParentDirectory()) impl->exportFolder = juce::File();
        impl->rememberFile (file);
    }
    impl->backupFile = {};
    impl->saved = impl->session;
    if (move && changeFolder)
    {
        removeEmptyDirectory (working.getChildFile ("Audio Files"));
        removeEmptyDirectory (working);
    }
    impl->working = {};
    impl->publish();
    return result;
}
juce::File StudioController::getWorkingFolder() const
{
    if (hasFile()) return impl->file.getParentDirectory();
    if (impl->working != juce::File()) return impl->working;
    return datedFolder (impl->recordingDirectory());
}
void StudioController::backupIfChanged (juce::Time now)
{
    if (! impl->open || ! hasFile()) return;
    const auto it = impl->lastBackups.find (impl->file);
    const auto& base = it == impl->lastBackups.end() ? impl->opened : it->second;
    const auto& current = impl->session;
    if (base.playhead == current.playhead && base.sampleRate == current.sampleRate && sameContents (base, current)) return;
    const auto result = SessionFile::backup (current, impl->file, now);
    if (result.wasOk()) impl->lastBackups[impl->file] = current;
    else if (onMessage) onMessage (trf ("자동 백업을 쓰지 못했습니다. {0}", result.getErrorMessage()));
}
void StudioController::togglePlay()
{
    if (isPlaying()) { stopTransport(); return; }
    if (impl->transportStarted) stop();
    if (impl->followDeviceRate()) impl->publish();
    impl->origin = impl->session.playhead;
    impl->transportStarted = impl->engine.play (impl->origin);
    impl->changed();
}
RecordingBlock StudioController::recordingBlock() const
{
    return isImporting() ? RecordingBlock::importing : impl->engine.recordingBlock();
}
juce::String StudioController::record (RecordingBlock* blocked)
{
    if (isRecording())
    {
        if (blocked) *blocked = RecordingBlock::recording;
        return {};
    }
    if (isImporting())
    {
        if (blocked) *blocked = RecordingBlock::importing;
        const auto reason = tr ("오디오를 불러오는 중입니다.");
        if (onMessage) onMessage (reason);
        return reason;
    }
    if (impl->transportStarted && ! isPlaying()) stop();
    endGesture();
    syncChannels();
    if (impl->open && impl->directory)
    {
        syncPartners();
        if (recordingBlock() == RecordingBlock::partnerNotReady)
        {
            if (blocked) *blocked = RecordingBlock::partnerNotReady;
            const auto reason = tr ("합방 상대의 원음이 아직 연결되지 않았습니다.");
            if (onMessage) onMessage (reason);
            return reason;
        }
    }
    const auto from = getPlayhead();
    const auto working = getWorkingFolder();
    const auto reason = impl->engine.record (from, working.getChildFile ("Audio Files"), impl->historyFiles(), blocked);
    if (reason.isNotEmpty())
    {
        if (onMessage) onMessage (reason);
        return reason;
    }
    impl->origin = from;
    impl->takeStarted = impl->transportStarted = true;
    if (! hasFile()) impl->working = working;
    impl->changed();
    return {};
}
void StudioController::stopTransport()
{
    if (! impl->engine.finishPartnerTake()) { stop(); return; }
    impl->finishing = true;
    impl->changed();
}
void StudioController::stop()
{
    impl->finishing = false;
    const auto position = impl->engine.getPosition();
    const auto takes = impl->engine.stop();
    if (! impl->transportStarted && takes.empty()) return;
    endGesture();
    auto& s = impl->session;
    s.playhead = impl->takeStarted || getReturnToStart() ? impl->origin : position;
    if (! takes.empty())
    {
        impl->history.push (s);
        s.sampleRate = impl->engine.takeRate();
        for (const auto& take : takes)
            if (Edit::placeTake (s, take.first, take.second)) s.playhead = std::max (s.playhead, take.second.end());
    }
    impl->takeStarted = impl->transportStarted = false;
    impl->selection.start = impl->selection.end = s.playhead;
    impl->followDeviceRate();
    impl->publish();

    // A partner's raw line that left a hole in this take: the raw PLC bridges short losses, the rest went in as
    // silence. Only those zeros are reported - a muted or quiet partner sends valid silence, not a hole. One sentence
    // and then the names: two partners still fit the status line's two lines at the window's first size.
    juce::StringArray holes;
    for (const auto& take : takes)
        if (const auto* track = s.findTrack (take.first); track != nullptr && track->partner && s.sampleRate > 0)
        {
            const auto q = impl->engine.getTakeQuality (take.first);
            if (const auto zeros = q.silentFrames + q.playoutSilentFrames; zeros > 0)
            {
                const auto seconds = static_cast<double> (zeros) / s.sampleRate;
                holes.add (trf ("{0}({1}초)", track->name,
                                seconds < 0.1 ? juce::String (std::max (0.01, seconds), 2) : juce::String (seconds, 1)));
            }
        }
    if (! holes.isEmpty() && onMessage) onMessage (trf ("녹음 중 상대 원음이 끊겼습니다. {0}", holes.joinIntoString (", ")));
}
bool StudioController::isPlaying() const noexcept { return impl->engine.isPlaying(); }
bool StudioController::isRecording() const noexcept { return impl->engine.isRecording(); }
bool StudioController::getReturnToStart() const { return impl->settings.getStudioReturnToStart(); }
void StudioController::setReturnToStart (bool on)
{
    if (on == getReturnToStart()) return;
    impl->settings.setStudioReturnToStart (on);
    impl->changed();
}

bool StudioController::split() { return impl->edit ([&] (Session& s) { return Edit::split (s, impl->selection); }); }
bool StudioController::cut() { return impl->edit ([&] (Session& s) { return Edit::cut (s, impl->selection, impl->clipboard); }); }
bool StudioController::copy()
{
    if (! impl->selection.isRange()) return false;
    impl->clipboard = Edit::copy (impl->session, impl->selection);
    return ! impl->clipboard.isEmpty();
}
bool StudioController::paste() { return impl->edit ([&] (Session& s) { return Edit::paste (s, impl->clipboard, impl->selection); }); }
bool StudioController::remove() { return impl->edit ([&] (Session& s) { return Edit::remove (s, impl->selection); }); }
bool StudioController::undo() { return impl->restoreHistory (true); }
bool StudioController::redo() { return impl->restoreHistory (false); }
bool StudioController::canUndo() const noexcept { return ! isRecording() && impl->history.canUndo(); }
bool StudioController::canRedo() const noexcept { return ! isRecording() && impl->history.canRedo(); }
std::vector<StudioController::InputChoice> StudioController::getInputChoices() const
{
    auto* device = impl->doc.getEngine().getDeviceManager().getCurrentAudioDevice();
    const auto names = device ? device->getInputChannelNames() : juce::StringArray();
    const int count = names.isEmpty() ? MixSession::maxDeviceChannels : std::min (names.size(), MixSession::maxDeviceChannels);
    const auto& channels = impl->doc.getSession().channels;
    const auto activeInputs = impl->engine.activeDeviceInputs();
    std::vector<InputChoice> choices;
    for (const bool stereo : { false, true })
    {
        const int width = stereo ? 2 : 1;
        for (int first = 0; first + width <= count; ++first)
        {
            if (stereo && first % 2 != 0)
            {
                const auto pair = juce::uint64 (3) << first;
                if ((activeInputs & pair) != pair || std::none_of (channels.begin(), channels.end(), [first] (const auto& mic) {
                    return mic.stereo && mic.inputFirst == first;
                })) continue;
            }
            InputChoice choice { first, stereo, deviceChannelLabel (first, stereo, names), {} };
            for (const auto& mic : channels)
                if (mic.inputFirst < first + width && mic.inputFirst + (mic.stereo ? 2 : 1) > first)
                    choice.channelNames.add (mic.name);
            choices.push_back (std::move (choice));
        }
    }
    return choices;
}
bool StudioController::canAddInputTrack() const
{
    return ! isRecording() && Edit::canAddTrack (impl->session);
}
juce::Uuid StudioController::addInputTrack (int first, bool stereo)
{
    if (! canAddInputTrack()) return juce::Uuid::null();
    endGesture();
    auto added = juce::Uuid::null();
    impl->edit ([&] (Session& s) { added = Edit::addInputTrack (s, first, stereo); return ! added.isNull(); });
    return added;
}
bool StudioController::canDuplicateTrack (const juce::Uuid& id) const
{
    return ! isRecording() && Edit::canDuplicateTrack (impl->session, id);
}
bool StudioController::canDeleteTrack (const juce::Uuid& id) const
{
    const auto* track = impl->session.findTrack (id);
    return ! isRecording() && track && track->kind() != TrackKind::channel;
}
juce::Uuid StudioController::duplicateTrack (const juce::Uuid& id)
{
    if (! canDuplicateTrack (id)) return juce::Uuid::null();
    endGesture();
    auto added = juce::Uuid::null();
    impl->edit ([&] (Session& s) { added = Edit::duplicateTrack (s, id); return ! added.isNull(); });
    return added;
}
bool StudioController::deleteTrack (const juce::Uuid& id)
{
    if (impl->finishing) stop();
    if (! canDeleteTrack (id)) return false;
    endGesture();
    const auto trackId = id;
    if (! impl->session.findTrack (trackId)->partner)
        return impl->edit ([&] (Session& s) { return Edit::deleteTrack (s, trackId); });
    for (auto& link : impl->links)
        if (link.trackId == trackId) link.deletedByUser = true;
    if (auto it = impl->partners.find (trackId); it != impl->partners.end())
        impl->cancel (it->second);
    impl->history.push (impl->session);
    Edit::deleteTrack (impl->session, trackId);
    if (impl->open) impl->refreshPartners();
    impl->publish();
    return true;
}
bool StudioController::beginGesture()
{
    if (impl->finishing) stop();
    if (isRecording() || impl->gesture) return false;
    impl->gesture = impl->session;
    return true;
}
void StudioController::endGesture()
{
    if (! impl->gesture) return;
    const bool changed = ! sameContents (*impl->gesture, impl->session);
    if (changed) impl->history.push (*impl->gesture);
    impl->gesture.reset();
    if (changed) impl->changed();
}
bool StudioController::moveClip (const juce::Uuid& id, Frames pos)
{
    return impl->drag ([&] (Session& s) { return Edit::moveClip (s, id, pos); });
}
bool StudioController::trimStart (const juce::Uuid& id, Frames pos)
{
    return impl->drag ([&] (Session& s) { return Edit::trimStart (s, id, pos); });
}
bool StudioController::trimEnd (const juce::Uuid& id, Frames pos)
{
    return impl->drag ([&] (Session& s) { return Edit::trimEnd (s, id, pos); });
}
bool StudioController::setFades (const juce::Uuid& id, Frames in, Frames out)
{
    return impl->drag ([&] (Session& s) { return Edit::setFades (s, id, in, out); });
}
bool StudioController::hasRecordingInput (const Track& track) const noexcept
{
    if (track.partner)
    {
        const auto state = getPartnerState (track.id);
        return state.canArm || state.armRequested;
    }
    return track.hasRecordingInput (impl->engine.activeDeviceInputs());
}
void StudioController::setRecArm (const juce::Uuid& id, bool on)
{
    if (impl->finishing) stop();
    // the transport's, not an edit (a session opens with all ● off): no undo step, no unsaved change
    auto* track = impl->session.findTrack (id);
    if (track && track->partner)
    {
        const auto state = getPartnerState (id);
        if (! impl->directory || (on ? ! state.canArm : ! state.canDisarm)) return;
        auto& p = impl->partners.at (id);
        impl->cancel (p);
        if (on)
        {
            p.state.armRequested = true;
            p.requestId = impl->directory->request (state.participantId);
        }
        syncPartners();
        return;
    }
    if (! track || track->recArm == on || (on && ! hasRecordingInput (*track))) return;
    track->recArm = on;
    if (impl->gesture)
        if (auto* before = impl->gesture->findTrack (id)) before->recArm = on;
    impl->publish();
}
void StudioController::setSolo (const juce::Uuid& id, bool on) { impl->button (id, &Track::solo, on); }
void StudioController::setMute (const juce::Uuid& id, bool on) { impl->button (id, &Track::mute, on); }
void StudioController::setTrackHeight (const juce::Uuid& id, int px)
{
    auto* track = impl->session.findTrack (id);
    const int height = std::clamp (px, Track::minHeight, Track::maxHeight);
    if (! track || track->height == height) return;
    track->height = height;
    if (impl->gesture)
        if (auto* before = impl->gesture->findTrack (id)) before->height = height;
    impl->changed();
}
void StudioController::toggleChannelOn (const juce::Uuid& id)
{
    const auto* track = impl->session.findTrack (id);
    if (auto* c = track && track->hasChannel ? impl->doc.getSession().findChannel (track->channelId) : nullptr)
    {
        impl->doc.setChannelOn (c->id, ! c->on);
        impl->changed();
    }
}
bool StudioController::isChannelOn (const juce::Uuid& id) const
{
    const auto* track = impl->session.findTrack (id);
    const auto* c = track && track->hasChannel ? impl->doc.getSession().findChannel (track->channelId) : nullptr;
    return c && c->on;
}
float StudioController::readInputLevel (const juce::Uuid& id, int side)
{
    const auto* track = impl->session.findTrack (id);
    if (! track || ! hasRecordingInput (*track)) return 0;
    if (track->partner) return std::min (1.0f, impl->engine.readPartnerLevel (id, side));
    if (track->kind() == TrackKind::deviceInput)
        return juce::isPositiveAndBelow (side, track->stereo ? 2 : 1)
            ? std::min (1.0f, impl->engine.readDeviceInputLevel (track->deviceInputFirst + side)) : 0.0f;
    if (auto* c = impl->doc.getEngine().findChannel (track->channelId))
        return std::min (1.0f, (side == 0 ? c->rawInputMeter.left : c->rawInputMeter.right).exchange (0));
    return 0;
}
void StudioController::setPartnerDirectory (PartnerDirectory* directory)
{
    if (impl->finishing) stop();
    if (impl->directory == directory) return;
    impl->attach (directory);
    syncPartners();
}
void StudioController::syncPartners()
{
    if (! impl->open) return;
    if (impl->refreshPartners()) impl->publish();
    else impl->changed();
}
PartnerTrackState StudioController::getPartnerState (const juce::Uuid& id) const noexcept
{
    const auto* t = impl->session.findTrack (id);
    if (! t || ! t->partner) return {};
    PartnerTrackState state;
    if (const auto it = impl->partners.find (id); impl->open && it != impl->partners.end())
        state = it->second.state;
    state.isWeb = t->partner->web;
    state.canArm = ! isRecording() && (state.status == PartnerStatus::readyToArm || state.status == PartnerStatus::requestFailed);
    state.canDisarm = ! isRecording() && state.armRequested;
    return state;
}
bool StudioController::partnerTrackLimitReached() const noexcept
{
    return impl->open && std::any_of (impl->links.begin(), impl->links.end(), [] (const auto& l) { return l.trackId.isNull(); });
}
PartnerTakeQuality StudioController::getTakeQuality (const juce::Uuid& id) const
{
    return impl->engine.getTakeQuality (id);
}
void StudioController::cancelPartnerRequests()
{
    if (impl->finishing) stop();
    impl->cancelAll();
    if (impl->open && impl->directory) syncPartners();
}
StudioEngine::CollabSource StudioController::getCollabSource() const noexcept
{
    return impl->settings.getStudioCollabRaw() ? StudioEngine::CollabSource::raw : StudioEngine::CollabSource::plugin;
}
void StudioController::setCollabSource (StudioEngine::CollabSource source)
{
    impl->settings.setStudioCollabRaw (source == StudioEngine::CollabSource::raw);
    if (impl->open) impl->engine.setCollabSource (source);
    impl->changed();
}
int StudioController::getPlaybackOutput() const
{
    return impl->settings.getStudioPlaybackOutput();
}
void StudioController::setPlaybackOutput (int first)
{
    impl->settings.setStudioPlaybackOutput (first);
    if (impl->open) impl->doc.getEngine().setPlaybackOutput (getPlaybackOutput());
    impl->changed();
}
juce::StringArray StudioController::getPlaybackOutputNames() const
{
    // as the main window's master picker lists them: an ASIO device's every output by name, a Windows render
    // endpoint's one pair, written '1-2' alone (no names)
    auto& mix = impl->doc.getEngine();
    auto* device = mix.getDeviceManager().getCurrentAudioDevice();
    if (device == nullptr) return {};
    const auto open = mix.getOpenDevice();
    auto names = open.isAsio() ? device->getOutputChannelNames()
                               : open.output.isEmpty() ? juce::StringArray() : juce::StringArray { juce::String(), juce::String() };
    names.removeRange (open.isAsio() ? MixSession::maxDeviceChannels : 2, names.size());
    return names;
}
void StudioController::windowOpened()
{
    impl->open = true;
    impl->startTimer (backupIntervalMs);
    syncChannels();
    if (impl->directory) syncPartners();
    impl->engine.setCollabSource (getCollabSource());
    impl->doc.getEngine().setPlaybackOutput (getPlaybackOutput());
}
void StudioController::windowClosed()
{
    impl->stopTimer();
    cancelImport();
    stop();
    impl->cancelAll();
    impl->open = false;
    impl->engine.setCollabSource (std::nullopt);
    impl->doc.getEngine().setPlaybackOutput (-1);
}
void StudioController::syncChannels()
{
    if (impl->sync()) impl->publish();
}
juce::File StudioController::getImportFolder() const
{
    const juce::File last (impl->settings.getStudioImportDirectory());
    return last.isDirectory() ? last : getWorkingFolder();
}
bool StudioController::isImporting() const noexcept { return impl->importing != nullptr; }
void StudioController::cancelImport()
{
    if (! isImporting()) return;
    impl->importing->cancelled = true;
    impl->importThread.join();
    impl->importing.reset();   // deletes every WAV the batch still owns
    if (onImportProgress) onImportProgress (-1, {});
    if (impl->followDeviceRate()) impl->publish();
    else impl->changed();
}
void StudioController::importAudio (juce::Array<juce::File> files)
{
    if (isRecording() || isImporting() || ! hasFile() || files.isEmpty()) return;
    std::sort (files.begin(), files.end(), [] (const auto& a, const auto& b) {
        return a.getFileName().compareNatural (b.getFileName()) < 0;
    });
    impl->settings.setStudioImportDirectory (files[0].getParentDirectory().getFullPathName());
    if (impl->followDeviceRate()) impl->publish();
    const auto& tracks = impl->session.tracks;
    auto first = tracks.begin();
    if (! impl->selection.tracks.empty())
    {
        const auto selected = std::find_if (first, tracks.end(), [&] (const auto& t) {
            return t.id == impl->selection.tracks.front();
        });
        if (selected != tracks.end()) first = selected;
    }
    std::vector<juce::Uuid> rows;
    for (auto it = first; it != tracks.end() && rows.size() < static_cast<size_t> (files.size()); ++it)
        rows.push_back (it->id);

    auto job = std::make_shared<StudioImport> (impl->session.sampleRate, impl->selection.start, impl->referencedFiles());
    impl->importing = job;
    impl->importThread = std::thread ([this, job, weak = std::weak_ptr<StudioImport> (job),
        files = std::move (files), rows = std::move (rows), folder = getWorkingFolder().getChildFile ("Audio Files")]
    {
        job->convert (files, rows, folder, [this, weak] (int percent)
        {
            juce::MessageManager::callAsync ([this, weak, percent] {
                if (! weak.expired() && onImportProgress) onImportProgress (percent, {});
            });
        }, [this, weak] (const juce::String& message)
        {
            juce::MessageManager::callAsync ([this, weak, message] {
                if (! weak.expired() && onMessage) onMessage (message);
            });
        });
        juce::MessageManager::callAsync ([this, weak]
        {
            auto completed = weak.lock();
            if (! completed) return;
            impl->importThread.join();
            impl->importing.reset();
            endGesture();
            const bool placed = impl->edit ([&] (Session& session) { return completed->placeIn (session); });
            if (! placed && impl->followDeviceRate()) impl->publish();
            if (onImportProgress) onImportProgress (-1, completed->warnings.joinIntoString ("\n"));
        });
    });
}
juce::File StudioController::getExportFolder() const
{
    // gom 2026-12-10 "내보내기는 세션폴더 만든 곳으로 자동지정": the session's folder, or the one an export of this
    // session went to instead
    if (impl->exportFolder != juce::File()) return impl->exportFolder;
    if (hasFile()) return impl->file.getParentDirectory();
    return impl->working.isDirectory() ? impl->working : impl->recordingDirectory();
}
bool StudioController::canSoloBounce() const { return studio::canSoloBounce (impl->session); }
bool StudioController::isExporting() const noexcept { return impl->exporting; }
int StudioController::getSessionGeneration() const noexcept { return impl->generation; }
void StudioController::exportAsync (const ExportOptions& options, std::function<void (double)> progress,
                                    std::function<void (const ExportResult&)> done)
{
    if (impl->finishing) stop();
    if (impl->exporting) return;
    if (impl->exporter.joinable()) impl->exporter.join();
    impl->exporting = true;
    impl->exporter = std::thread ([this, session = impl->session, options, weak = std::weak_ptr<int> (impl->lifetime),
                                   progress = std::move (progress), done = std::move (done), sessionFile = impl->file]
    {
        int lastPercent = -1;
        const auto result = exportTracks (session, options, [this, weak, progress, &lastPercent] (double p)
        {
            const int percent = static_cast<int> (p * 100);
            if (progress && percent != lastPercent)
            {
                lastPercent = percent;
                juce::MessageManager::callAsync ([weak, progress, p] { if (! weak.expired()) progress (p); });
            }
            return ! impl->cancelling.load();
        });
        juce::MessageManager::callAsync ([this, weak, done, result, options, sessionFile]
        {
            if (weak.expired()) return;
            impl->exporting = false;
            if (result.result.wasOk() && impl->file == sessionFile)
                impl->exportFolder = options.folder == sessionFile.getParentDirectory() ? juce::File() : options.folder;
            else if (onMessage) onMessage (result.result.getErrorMessage());
            if (! weak.expired()) impl->changed();
            if (! weak.expired() && done) done (result);
        });
    });
    impl->changed();
}
}
