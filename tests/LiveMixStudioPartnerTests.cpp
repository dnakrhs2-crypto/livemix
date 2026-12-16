#include "studio/StudioController.h"
#include "studio/StudioAudio.h"
#include "LiveMixSettings.h"
#include "MixDocument.h"
#include "livemix017/r5/RecorderChecks.h"
#include "LiveMixI18nShots.h"
#include "../livemix/src/ui/LiveMixLookAndFeel.h"
#include "../livemix/src/ui/MainComponent.h"
#include "../livemix/src/ui/studio/StudioTimeline.h"
#include "../livemix/src/ui/studio/StudioToolbar.h"
#include "../livemix/src/ui/studio/StudioTrackHeaders.h"
#include "../livemix/src/ui/studio/StudioWindow.h"
#include <cmath>
#include <map>
#include <type_traits>
#include <windows.h>

namespace gocue::livemix::studio
{
// Offline equivalent of the graph-locked part of one callback. No collab transport.
struct StudioEngineTestAccess
{
    static_assert (! std::is_convertible_v<collab::contracts::AudioSourceView, PartnerRawBlock>);
    static_assert (! std::is_invocable_v<decltype (&StudioEngine::capturePartnerRaw), StudioEngine&,
                                         const collab::contracts::RenderedSources&>);
    static void chunk (StudioEngine& engine, const MixSession& mixer, const juce::AudioBuffer<float>& mic,
                       const PartnerRawBlocks& raw, juce::AudioBuffer<float>& playback)
    {
        const int n = mic.getNumSamples();
        engine.beginChunk (mic.getArrayOfReadPointers(), 2, 0, n);
        for (const auto& ch : mixer.channels) engine.captureRaw (ch.id, mic);
        engine.captureRaw (juce::Uuid::null(), mic);
        engine.renderPlaybackChunk (playback, n);
        engine.capturePartnerRaw (raw);
        engine.commitChunk (n);
    }
    static void removeNullChannel (StudioEngine& e) { e.stopIfRecordingChannel (juce::Uuid::null()); }
};
}

namespace gocue::tests::studioPartners
{
using namespace livemix;
using namespace livemix::studio;
namespace
{
constexpr int n = 64;
PartnerPeer peer (std::uint32_t id, const juce::String& name, bool web = false)
{
    return { id, name, web, true, PartnerStatus::readyToArm, 1, 1 };
}

struct Directory final : PartnerDirectory
{
    std::vector<PartnerPeer> people;
    std::map<std::uint32_t, std::uint64_t> active;
    std::map<std::uint64_t, PartnerRequestState> requests;
    std::uint64_t issued = 0;
    int stopped = 0;
    juce::File loseReadinessOnOpen;

    void notify() { partnerChanges.sendSynchronousChangeMessage(); }
    void show (std::vector<PartnerPeer> list) { people = std::move (list); notify(); }
    std::vector<PartnerPeer> peers() const override { return people; }
    std::uint64_t request (std::uint32_t id) override
    {
        requests[++issued] = {};
        return active[id] = issued;
    }
    void stop (std::uint32_t id, std::uint64_t number) override
    {
        if (active.count (id) && active.at (id) == number) { active.erase (id); ++stopped; }
    }
    PartnerRequestState state (std::uint32_t id, std::uint64_t number) const override
    {
        if (! active.count (id) || active.at (id) != number) return { PartnerStatus::disconnected };
        if (loseReadinessOnOpen != juce::File() && loseReadinessOnOpen.existsAsFile()) return { PartnerStatus::recovering };
        return requests.at (number);
    }
    void set (std::uint32_t id, PartnerStatus status, std::uint32_t epoch = 1)
    {
        requests.at (active.at (id)) = { status, PartnerFailure::none, epoch };
        notify();
    }
};

bool dispatchUntil (const std::function<bool()>& done)
{
    return recording::checks::waitFor ([&]
    {
        MSG message {};
        while (PeekMessageW (&message, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage (&message);
            DispatchMessageW (&message);
        }
        return done();
    }, 5000);
}

struct Rig
{
    recording::checks::Temp temp;
    Directory directory;
    LiveMixSettings settings { temp.path.getChildFile ("settings") };
    MixEngine mix { "Local\\LiveMix.Partner." + juce::Uuid().toString() };
    MixDocument doc { mix };
    StudioEngine& engine = mix.getStudio();
    StudioController c { engine, doc, settings };
    juce::File file = temp.path.getChildFile ("S.lmrec"), folder = temp.path.getChildFile ("Audio Files");
    juce::AudioBuffer<float> mic { 2, n }, playback { 2, n };
    std::array<float, n> left, right, web;

    explicit Rig (bool open = true)
    {
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        doc.applyToEngine();
        mix.prepare (48000, n, juce::BigInteger (3));
        c.setPartnerDirectory (&directory);
        if (open) c.windowOpened();
        if (c.saveAs (file).failed()) throw std::runtime_error ("test session");
        for (int i = 0; i < n; ++i)
        {
            mic.setSample (0, i, (i + 1) / 128.0f);
            mic.setSample (1, i, -0.75f);
            left[i] = (i + 1) / 256.0f;
            right[i] = -left[i];
            web[i] = (i + 1) / 512.0f;
        }
    }
    juce::Uuid id (std::uint32_t participant) const
    {
        for (const auto& t : c.getSession().tracks)
            if (t.partner && c.getPartnerState (t.id).participantId == participant) return t.id;
        return juce::Uuid::null();
    }
    const Track& track (std::uint32_t participant) const
    {
        const auto* t = c.getSession().findTrack (id (participant));
        if (! t) throw std::runtime_error ("missing partner track");
        return *t;
    }
    void arm (std::uint32_t participant)
    {
        c.setRecArm (id (participant), true);
        directory.set (participant, PartnerStatus::receiving);
    }
    PartnerRawBlock raw (std::uint32_t participant, bool mono = false) const
    {
        return { participant, directory.active.at (participant), 1, mono ? 1 : 2, n,
                 mono ? web.data() : left.data(), mono ? nullptr : right.data(), true };
    }
    void chunk (PartnerRawBlock a = {}, PartnerRawBlock b = {})
    {
        StudioEngineTestAccess::chunk (engine, doc.getSession(), mic, { a, b }, playback);
    }
};

// Check every PCM sample. Signals are exact multiples of a 24-bit LSB.
template <typename Expected>
bool matches (const Clip& clip, Frames from, int channels, int frames, Expected expected)
{
    auto reader = audio::openWave (clip.file);
    if (! reader || clip.position != from || clip.fileChannels != channels || clip.length != frames
        || clip.fileLength != frames || reader->bitsPerSample != 24 || reader->sampleRate != 48000
        || static_cast<int> (reader->numChannels) != channels || reader->lengthInSamples != frames) return false;
    juce::AudioBuffer<float> samples (channels, frames);
    if (! reader->read (&samples, 0, frames, 0, true, true)) return false;
    for (int ch = 0; ch < channels; ++ch)
        for (int i = 0; i < frames; ++i)
            if (samples.getSample (ch, i) != expected (ch, i)) return false;
    return true;
}
}

class PartnerTests final : public juce::UnitTest
{
public:
    PartnerTests() : UnitTest ("LiveMix Studio partners", "LiveMix") {}
    void runTest() override
    {
        matching();
        sessions();
        requests();
        history();
        recording();
        recovery();
        files();
        failures();
    }
private:
    void matching()
    {
        beginTest ("only connected peers create rows, unarmed, in either window / room order");
        for (const bool roomFirst : { true, false })
        {
            Rig r (! roomFirst);
            const auto mics = r.c.getSession().tracks.size();
            auto p = peer (2, juce::String::fromUTF8 ("  곰튀김  "));
            p.connected = false;
            r.directory.show ({ p });
            expect (r.c.getSession().tracks.size() == mics);
            p.connected = true;
            r.directory.show ({ p, peer (3, juce::String::fromUTF8 ("ユキ"), true) });
            if (roomFirst) r.c.windowOpened();
            expect (r.c.getSession().tracks.size() == mics + 2 && r.directory.issued == 0);
            const auto& a = r.track (2);
            const auto& b = r.track (3);
            expect (a.name == "곰튀김" && a.partner->nickname == a.name && a.stereo && ! a.recArm && ! a.hasChannel
                    && a.channelId.isNull() && a.deviceInputFirst == -1 && ! a.id.isNull() && a.kind() == TrackKind::partnerRaw);
            expect (b.name == "ユキ" && b.partner->web && ! b.stereo && ! b.recArm && a.id != b.id);
            const auto first = a.id, second = b.id;
            r.doc.addChannel();
            r.c.syncChannels();
            r.directory.show ({});
            const auto& tracks = r.c.getSession().tracks;
            expect (tracks[tracks.size() - 2].id == first && tracks.back().id == second);
            expect (r.c.getPartnerState (first).status == PartnerStatus::disconnected && ! r.c.hasRecordingInput (tracks.back()));
        }
        beginTest ("identical nicknames keep their ordinals and bindings across reorder, departure and reopen");
        Rig r;
        const auto nick = juce::String::fromUTF8 ("곰튀김");
        r.doc.renameChannel (r.doc.getSession().channels.front().id, nick);
        r.c.syncChannels();
        const auto a = peer (2, nick), b = peer (3, nick);
        r.directory.show ({ a, b });
        const auto first = r.id (2), second = r.id (3);
        expect (first != second && first != r.c.getSession().tracks.front().id && r.track (2).name == "곰튀김");
        expect (r.track (3).name == "곰튀김 2" && r.track (3).partner->nickname == "곰튀김" && r.track (3).partner->ordinal == 2);
        r.arm (3);
        r.directory.show ({ b, a });
        r.directory.show ({ b });
        expect (r.id (3) == second && r.track (3).name == "곰튀김 2" && r.track (3).recArm);
        expect (r.c.save().wasOk() && r.c.open (r.file).wasOk());
        expect (r.id (3) != first && r.id (3) != second && r.track (3).name == "곰튀김 3" && ! r.track (3).recArm);
        r.directory.show ({ peer (4, nick + " 2"), peer (5, "Singer") });
        expect (r.track (4).partner->ordinal == 1 && r.track (4).partner->nickname == "곰튀김 2" && r.id (4) != second);
        const auto capital = r.id (5);
        r.directory.show ({ peer (6, "singer") });
        expect (r.id (6) != capital && r.directory.active.empty());

        beginTest ("the partner history limit is reported and a freed slot admits the waiting peer");
        r.c.newSession();
        const auto oldest = r.id (6);
        for (int i = 1; i <= Session::maxPartnerTracks; ++i)
            r.directory.show ({ peer (100 + i, "Guest" + juce::String (i)) });
        expect (r.c.partnerTrackLimitReached() && r.id (100 + Session::maxPartnerTracks).isNull());
        expect (r.c.deleteTrack (oldest) && ! r.c.partnerTrackLimitReached() && ! r.id (100 + Session::maxPartnerTracks).isNull());
        const auto admitted = r.id (100 + Session::maxPartnerTracks);
        expect (r.c.undo() && r.c.partnerTrackLimitReached() && ! r.c.getSession().findTrack (admitted));
        expect (r.c.redo() && ! r.c.partnerTrackLimitReached() && r.id (100 + Session::maxPartnerTracks) == admitted);
    }

    void sessions();
    void requests();
    void history();
    void recording();
    void recovery();
    void files();
    void failures();
};

void PartnerTests::sessions()
{
    beginTest ("v1 and v2 remain readable, ordinary sessions and backups stay v2");
    Rig r;
    auto& c = r.c;
    auto legacy = juce::JSON::parse (r.file);
    expect (static_cast<int> (legacy["version"]) == 2 && c.open (r.file).wasOk());
    const auto now = juce::Time::getCurrentTime();
    const auto backupFolder = r.temp.path.getChildFile ("Session File Backups");
    c.setPlayhead (321);
    c.backupIfChanged (now);
    const auto backups = backupFolder.findChildFiles (juce::File::findFiles, false, "*.lmrec");
    expect (backups.size() == 1 && static_cast<int> (juce::JSON::parse (backups[0])["version"]) == 2
            && c.open (backups[0]).wasOk() && c.isFromBackup() && c.getPlayhead() == 321);
    legacy.getDynamicObject()->setProperty ("version", 1);
    for (auto& row : *legacy["tracks"].getArray())
    {
        row.getDynamicObject()->removeProperty ("id");
        row.getDynamicObject()->removeProperty ("duplicateNumber");
    }
    expect (r.file.replaceWithText (juce::JSON::toString (legacy)) && c.open (r.file).wasOk() && c.save().wasOk());

    beginTest ("v3 session and automatic backup retain the source and clips but never a live request");
    r.directory.show ({ peer (2, juce::String::fromUTF8 ("곰튀김")), peer (3, "Jin", true) });
    const auto a = r.id (2), b = r.id (3);
    r.arm (2); r.arm (3);
    expect (c.record().isEmpty());
    r.chunk (r.raw (2), r.raw (3, true));
    c.stop();
    expect (c.save().wasOk() && ! c.isDirty() && r.directory.active.size() == 2);
    const auto json = juce::JSON::parse (r.file);
    const int last = json["tracks"].size() - 1;
    const auto row = json["tracks"][last - 1];
    expect (static_cast<int> (json["version"]) == 3 && row["partner"]["nickname"].toString() == "곰튀김"
            && row["partner"]["kind"].toString() == "native" && static_cast<int> (row["partner"]["ordinal"]) == 1
            && ! static_cast<bool> (row["recArm"]) && ! row.hasProperty ("channelId") && ! row.hasProperty ("deviceInputFirst")
            && json["tracks"][last]["partner"]["kind"].toString() == "web");
    for (const auto* key : { "roomCode", "participantId", "streamEpoch", "requestId", "connection", "receiving" })
        expect (! r.file.loadFileAsString().contains (key));
    c.setTrackHeight (a, 188);
    c.backupIfChanged (now + juce::RelativeTime::minutes (3));
    const auto all = backupFolder.findChildFiles (juce::File::findFiles, false, "*.lmrec");
    expect (all.size() == 2);
    if (all.size() != 2) return;
    const auto backup = all[0] == backups[0] ? all[1] : all[0];
    expect (static_cast<int> (juce::JSON::parse (backup)["version"]) == 3 && c.open (backup).wasOk() && c.isFromBackup());
    expect (r.id (2) == a && r.id (3) == b && ! r.track (2).recArm && r.track (2).height == 188
            && r.track (2).clips.size() == 1 && r.track (2).clips.front().file.existsAsFile());
    expect (r.directory.active.empty() && r.directory.issued == 2);
    r.arm (2);
    expect (c.open (r.file).wasOk() && ! c.isFromBackup() && ! c.isDirty() && r.id (2) == a
            && ! r.track (2).recArm && ! r.track (3).recArm && r.directory.active.empty() && r.directory.issued == 3);

    beginTest ("conflicting sources, widths, duplicate ids / ordinals and invalid v3 fields reject the entire load");
    auto invalid = r.temp.path.getChildFile ("Invalid.lmrec");
    const auto reject = [&] (const auto& mutate)
    {
        auto changed = json.clone();
        mutate (*changed.getDynamicObject(), *changed["tracks"][last].getDynamicObject(),
                *changed["tracks"][last]["partner"].getDynamicObject());
        expect (invalid.replaceWithText (juce::JSON::toString (changed)) && c.open (invalid).failed() && r.id (2) == a);
    };
    for (const int version : { 1, 2, 4 })
        reject ([&] (auto& root, auto&, auto&) { root.setProperty ("version", version); });
    for (const auto* key : { "deviceInputFirst", "channelId", "hasChannel", "duplicateNumber" })
        reject ([&] (auto&, auto& t, auto&) { t.setProperty (key, 0); });
    reject ([] (auto&, auto& t, auto&) { t.setProperty ("stereo", true); });
    reject ([&] (auto&, auto& t, auto&) { t.setProperty ("id", a.toString()); });
    reject ([] (auto&, auto&, auto& p) { p.setProperty ("kind", "plugin"); });
    reject ([] (auto&, auto&, auto& p) { p.setProperty ("nickname", " "); });
    reject ([] (auto&, auto&, auto& p) { p.setProperty ("nickname", juce::String::fromUTF8 ("곰튀김")); });
    for (const int ordinal : { -1, 0, Session::maxPartnerTracks + 1 })
        reject ([&] (auto&, auto&, auto& p) { p.setProperty ("ordinal", ordinal); });
    r.directory.show ({});
    expect (c.deleteTrack (a) && c.deleteTrack (b) && c.save().wasOk());
    expect (static_cast<int> (juce::JSON::parse (r.file)["version"]) == 2);
}

void PartnerTests::requests()
{
    beginTest ("support checks, legacy clients, old hosts and unsupported web clients cannot arm");
    Rig r;
    auto& c = r.c;
    auto& d = r.directory;
    auto p = peer (2, "Partner");
    for (const auto status : { PartnerStatus::checkingSupport, PartnerStatus::unsupportedLegacy, PartnerStatus::updateRequired,
                               PartnerStatus::hostUpdateRequired, PartnerStatus::webUnsupported })
    {
        p.web = status == PartnerStatus::webUnsupported;
        p.support = status;
        d.show ({ p });
        const auto id = r.id (2);
        c.setRecArm (id, true);
        expect (c.getPartnerState (id).status == status && ! c.getPartnerState (id).canArm && d.issued == 0);
    }
    beginTest ("pending, approved and rejected requests block all tracks before any WAV opens, including a local mic");
    d.show ({ peer (2, "Partner"), peer (3, "Two", true) });
    const auto id = r.id (2);
    c.setRecArm (c.getSession().tracks.front().id, true);
    r.arm (3);
    expect (c.save().wasOk());
    c.setRecArm (id, true);
    const auto state = c.getPartnerState (id);
    expect (state.armRequested && state.canDisarm && ! state.armed && ! r.track (2).recArm && ! state.readyToRecord);
    RecordingBlock reason {};
    expect (c.recordingBlock() == RecordingBlock::partnerNotReady && c.record (&reason).isNotEmpty()
            && reason == RecordingBlock::partnerNotReady && ! r.folder.exists());
    c.setRecArm (id, false);
    expect (c.canStartRecording() && d.active.size() == 1 && d.active.count (3) && ! c.isDirty());
    c.setRecArm (id, true);
    d.set (2, PartnerStatus::buffering);
    expect (c.record().isNotEmpty() && ! r.folder.exists());
    d.requests.at (d.active.at (2)) = { PartnerStatus::requestFailed, PartnerFailure::rejected };
    d.notify();
    expect (c.getPartnerState (id).failure == PartnerFailure::rejected && c.getPartnerState (id).canArm
            && c.record().isNotEmpty() && ! r.folder.exists());
    const auto refused = d.active.at (2);
    r.arm (2);
    expect (d.active.at (2) != refused && c.canStartRecording() && c.getPartnerState (id).armed && r.track (2).recArm);
    expect (! c.isDirty() && c.getPartnerState (id).readyToRecord);
    beginTest ("engine rechecks readiness both before opening and before publishing a take");
    d.requests.at (d.active.at (2)).status = PartnerStatus::recovering; // not yet notified
    expect (r.engine.record (0, r.folder).isNotEmpty() && ! r.folder.exists());
    d.set (2, PartnerStatus::receiving);
    d.loseReadinessOnOpen = r.folder.getChildFile ("Partner_01.wav");
    reason = RecordingBlock::none;
    expect (c.record (&reason).isNotEmpty() && reason == RecordingBlock::partnerNotReady && ! c.isRecording() && r.folder.isDirectory()
            && r.folder.findChildFiles (juce::File::findFiles, false, "*.wav").isEmpty());

    beginTest ("cancel before a save prompt, new sessions, close, detach and destruction terminate only current requests");
    c.cancelPartnerRequests();
    expect (d.active.empty() && ! c.getPartnerState (id).armRequested && ! r.track (2).recArm);
    expect (c.saveAs ({}).failed() && d.issued == 4);
    r.arm (2);
    c.newSession();
    expect (d.active.empty() && r.id (2) != id && ! r.track (2).recArm);
    r.arm (2);
    c.windowClosed();
    c.windowOpened();
    expect (d.active.empty() && d.issued == 6 && ! r.track (2).recArm);
    r.arm (3);
    c.setPartnerDirectory (nullptr);
    expect (d.active.empty() && ! c.getSession().tracks.back().recArm);
    Directory other;
    other.show ({ peer (9, "Last") });
    {
        Rig closing;
        closing.c.setPartnerDirectory (&other);
        closing.c.setRecArm (closing.id (9), true);
        expect (other.active.size() == 1);
    }
    expect (other.stopped == 1 && other.active.empty());
}

void PartnerTests::history()
{
    beginTest ("automatic rows follow earlier edits, deleting stops the request, undo and redo never resurrect it");
    Rig r;
    auto& c = r.c;
    const auto input = c.addInputTrack (0, false);
    r.directory.show ({ peer (2, "A") });
    const auto id = r.id (2);
    r.arm (2);
    expect (c.undo() && ! c.getSession().findTrack (input) && r.id (2) == id && r.track (2).recArm);
    expect (c.redo() && r.directory.issued == 1 && c.getPartnerState (id).armed);
    expect (! c.canDuplicateTrack (id) && c.duplicateTrack (id).isNull());
    expect (c.record().isEmpty());
    r.chunk (r.raw (2));
    c.stop();
    expect (c.deleteTrack (id) && r.directory.active.empty());
    r.directory.notify();
    c.windowClosed();
    c.windowOpened();
    expect (! c.getSession().findTrack (id) && r.id (2).isNull());
    expect (c.undo() && r.id (2) == id && ! r.track (2).recArm && r.track (2).clips.size() == 1);
    expect (r.directory.issued == 1 && ! c.getPartnerState (id).armRequested);
    c.setRecArm (id, true);
    expect (c.redo() && r.directory.active.empty() && r.id (2).isNull());
    expect (c.undo() && ! r.track (2).recArm && ! c.getPartnerState (id).armRequested && r.directory.issued == 2);
    expect (c.redo() && r.id (2).isNull());
    r.directory.show ({});
    r.directory.show ({ peer (7, "A") });
    expect (r.id (7) != id && ! r.track (7).recArm && r.directory.issued == 2);
}

void PartnerTests::recording()
{
    beginTest ("eight mics, 24 added tracks and two partners share every frame, with exact silence after departure");
    Rig r;
    auto& c = r.c;
    auto& d = r.directory;
    while (r.doc.getSession().channels.size() < MixSession::maxChannels)
        if (r.doc.addChannel().isNull()) break;
    c.syncChannels();
    const auto mic = c.getSession().tracks.front().id;
    d.show ({ peer (2, "Native"), peer (3, "Web", true) });
    for (int i = 0; i < Session::maxAddedTracks - 1; ++i) expect (! c.duplicateTrack (mic).isNull());
    expect (! c.addInputTrack (0, false).isNull() && ! c.canAddInputTrack());
    expect (Session::maxRecordingTracks == 34 && c.getSession().tracks.size() == 34);
    for (const auto& t : c.getSession().tracks)
        if (! t.partner) c.setRecArm (t.id, true);
    const auto a = r.id (2), b = r.id (3);
    r.arm (2); r.arm (3);
    c.setPlayhead (12345);
    expect (c.record().isEmpty() && c.isRecording() && r.engine.takesInProgress().size() == 34);
    const auto native = r.raw (2), web = r.raw (3, true);
    StudioEngineTestAccess::removeNullChannel (r.engine);
    c.setRecArm (a, false);
    expect (c.isRecording() && d.active.size() == 2 && ! c.getPartnerState (a).canDisarm && ! c.deleteTrack (a));
    r.chunk (web, native);
    r.chunk (native, web);
    d.show ({ peer (3, "Web", true) });
    r.chunk (native, web); // queued old block after departure
    expect (d.active.size() == 1 && ! c.getPartnerState (a).armRequested && c.isRecording());
    d.show ({ peer (4, "Native"), peer (3, "Web", true) });
    expect (r.id (4) == a && ! c.getPartnerState (a).canArm && ! r.track (4).recArm);
    c.setRecArm (a, true);
    auto other = native;
    other.participantId = 4;
    r.chunk (other, web);
    d.show ({ peer (5, "Someone else"), peer (3, "Web", true) });
    r.chunk (native, web);
    expect (d.issued == 2 && c.isRecording() && c.getPlayhead() == 12345 + n * 5);
    c.stop();
    expect (r.folder.findChildFiles (juce::File::findFiles, false, "*.wav").size() == 34);
    for (const auto& t : c.getSession().tracks)
    {
        if (t.id == r.id (5)) { expect (t.clips.empty()); continue; }
        expect (t.clips.size() == 1 && matches (t.clips.front(), 12345, t.stereo ? 2 : 1, 5 * n, [&] (int ch, int i)
        {
            if (t.id == a) return i >= 2 * n ? 0.0f : (ch == 0 ? r.left : r.right)[i % n];
            if (t.id == b) return r.web[i % n];
            return r.mic.getSample (ch, i % n);
        }), t.name);
    }
    expect (c.getTakeQuality (a).silentFrames == 3 * n && c.getTakeQuality (b).silentFrames == 0);
    expect (c.save().wasOk() && c.open (r.file).wasOk() && c.getSession().tracks.size() == 35 && d.active.empty());

    beginTest ("more than 34 eligible targets or a partner armed without a binding refuses before opening files");
    Session overflow;
    overflow.tracks.resize (35);
    for (auto& t : overflow.tracks) t.recArm = true;
    r.engine.setSession (overflow);
    const auto folder = r.temp.path.getChildFile ("Excess");
    RecordingBlock reason {};
    expect (r.engine.recordingBlock() == RecordingBlock::tooManyTracks && r.engine.record (0, folder, {}, &reason).isNotEmpty()
            && reason == RecordingBlock::tooManyTracks && ! folder.exists());
    auto stale = c.getSession();
    stale.findTrack (a)->recArm = true;
    r.engine.setSession (stale);
    expect (r.engine.recordingBlock() == RecordingBlock::partnerNotReady && r.engine.record (0, folder).isNotEmpty()
            && ! folder.exists());
}

void PartnerTests::recovery()
{
    beginTest ("raw-only meters and takes reject wrong identity, request, epoch, width, length and unavailable audio");
    Rig r;
    auto& c = r.c;
    auto& d = r.directory;
    d.show ({ peer (2, "Voice") });
    const auto id = r.id (2);
    r.arm (2);
    const auto good = r.raw (2);
    r.chunk (good);
    expect (c.readInputLevel (id, 0) == 0.25f && c.readInputLevel (id, 1) == 0.25f && c.readInputLevel (id, 0) == 0);
    expect (c.record().isEmpty());
    r.chunk (good);
    expect (c.readInputLevel (id, 0) == 0.25f);
    for (int i = 0; i < 7; ++i)
    {
        auto wrong = good;
        if (i == 0) ++wrong.participantId;
        if (i == 1) ++wrong.requestId;
        if (i == 2) ++wrong.streamEpoch;
        if (i == 3) wrong.channels = 1;
        if (i == 4) --wrong.frames;
        if (i == 5) wrong.available = false;
        if (i == 6) wrong.right = nullptr;
        r.chunk (wrong);
        expect (c.readInputLevel (id, 0) == 0);
    }
    beginTest ("recovery follows the same request on the newly approved epoch and reports capture gaps separately");
    d.set (2, PartnerStatus::recovering);
    r.chunk (good);
    d.people[0].streamEpoch = 2;
    d.set (2, PartnerStatus::receiving, 1);
    r.chunk (good);
    expect (c.getPartnerState (id).status == PartnerStatus::recovering && c.isRecording());
    d.set (2, PartnerStatus::receiving, 2);
    auto& stats = d.requests.at (d.active.at (2));
    stats.missingFrames = 123; stats.concealedFrames = 5; stats.latePackets = 3;
    stats.lossPercent = 2.5; stats.longestGapMs = 10;
    d.notify();
    const auto state = c.getPartnerState (id);
    expect (state.missingFrames == 123 && state.concealedFrames == 5 && state.latePackets == 3
            && state.lossPercent == 2.5 && state.longestGapMs == 10);
    r.chunk (good);
    auto resumed = good;
    resumed.streamEpoch = 2;
    r.chunk (resumed);
    std::array<float, n> zeros {};
    resumed.left = resumed.right = zeros.data();
    r.chunk (resumed);
    expect (c.getTakeQuality (id).silentFrames == n * 10);
    juce::String told;
    c.onMessage = [&] (const juce::String& text) { told = text; };
    c.stop();
    c.onMessage = nullptr;
    // 640 missing frames at 48 kHz; the zero block above is valid silence, not a hole
    expect (told == trf ("녹음 중 상대 원음이 끊겼습니다. {0}", trf ("{0}({1}초)", juce::String ("Voice"), juce::String ("0.01"))), told);
    const auto q = c.getTakeQuality (id);
    expect (q.frames == n * 13 && q.silentFrames == n * 10 && q.longestGapFrames == n * 10);
    expect (r.track (2).clips.size() == 1 && matches (r.track (2).clips.front(), 0, 2, n * 13, [&] (int ch, int i) {
        return i / n == 0 || i / n == 11 ? (ch ? r.right : r.left)[i % n] : 0.0f;
    }));

    beginTest ("normal MixEngine callback and local playback cannot supply partner PCM, disconnect leaves the take running");
    c.setSelection ({ 0, n * 2, { id } });
    expect (c.copy());
    c.setSelection ({ 0, 0, { c.getSession().tracks.front().id } });
    expect (c.paste());
    c.setPlayhead (0);
    expect (c.record().isEmpty());
    r.chunk();
    expect (r.playback.getSample (0, 11) == r.left[11] && r.playback.getSample (1, 11) == r.right[11]);
    juce::AudioBuffer<float> out (2, n);
    r.mix.renderBlock (r.mic.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, n);
    c.setPartnerDirectory (nullptr);
    resumed.left = r.left.data();
    resumed.right = r.right.data();
    r.chunk (resumed);
    expect (c.isRecording() && d.active.empty());
    c.stop();
    const auto* track = c.getSession().findTrack (id);
    expect (track && ! track->clips.empty() && matches (track->clips.front(), 0, 2, n * 3, [] (int, int) { return 0.0f; }));

    beginTest ("a rejoined web guest has a new request and width only on the next take");
    d.show ({ peer (2, "Voice") });
    c.setPartnerDirectory (&d);
    r.arm (2);
    const auto original = r.raw (2);
    c.setPlayhead (20 * n);
    expect (c.record().isEmpty());
    r.chunk (original);
    auto guest = peer (2, "Voice", true);
    ++guest.connection;
    d.show ({ guest });
    r.chunk (original);
    expect (r.id (2) == id && ! r.track (2).stereo && d.active.empty() && c.isRecording());
    c.stop();
    expect (matches (r.track (2).clips.back(), n * 20, 2, n * 2, [&] (int ch, int i) {
        return i < n ? (ch ? r.right : r.left)[i] : 0.0f;
    }));
    r.arm (2);
    const auto mono = r.raw (2, true);
    expect (mono.requestId != original.requestId && c.record().isEmpty());
    r.chunk (mono);
    expect (c.readInputLevel (id, 0) == 0.125f && c.readInputLevel (id, 1) == 0);
    c.stop();
    expect (matches (r.track (2).clips.back(), n * 22, 1, n, [&] (int, int i) { return r.web[i]; }));
}

void PartnerTests::files()
{
    beginTest ("Korean, Japanese, English, reserved and illegal names use the normal safe PCM24 numbering");
    Rig r;
    auto& c = r.c;
    auto& d = r.directory;
    std::uint32_t index = 1;
    for (const auto* utf8 : { "곰튀김", "ミナ", "Guest", "NUL", "COM1.txt", "A<B>:\"/\\|?*" })
    {
        const auto id = ++index;
        const auto nick = juce::String::fromUTF8 (utf8);
        d.show ({ peer (id, nick) });
        const auto stem = nick == "NUL" || nick == "COM1.txt" ? "_" + nick
            : nick.startsWith ("A<") ? juce::String ("A_B________") : nick;
        expect (r.track (id).name == nick && r.track (id).partner->nickname == nick);
        r.arm (id);
        expect (r.folder.createDirectory().wasOk());
        const auto existing = r.folder.getChildFile (stem + "_01.wav");
        expect (existing.replaceWithText ("keep"));
        expect (c.record().isEmpty());
        r.chunk (r.raw (id));
        c.stop();
        const auto& clips = r.track (id).clips;
        expect (existing.loadFileAsString() == "keep" && clips.size() == 1 && clips.front().file.getFileName() == stem + "_02.wav", nick);
    }
    beginTest ("two equal names get independent WAVs and pasted regions retain their original widths");
    d.show ({ peer (20, "Duet"), peer (21, "Duet", true) });
    r.arm (20); r.arm (21);
    const auto start = c.getPlayhead();
    expect (c.record().isEmpty());
    r.chunk (r.raw (20), r.raw (21, true));
    bool told = false;
    c.onMessage = [&] (const juce::String&) { told = true; };
    c.stop();
    c.onMessage = nullptr;
    expect (! told, "a take without holes says nothing");
    expect (r.track (20).clips.front().name == "Duet_01" && r.track (21).clips.front().name == "Duet 2_01");
    c.setSelection ({ start, start + n, { r.id (21) } });
    expect (c.copy());
    c.setSelection ({ start + n, start + n, { r.id (20) } });
    expect (c.paste() && r.track (20).clips.back().fileChannels == 1 && r.track (20).stereo);
    c.setSelection ({ start + n, start + n, { r.id (21) } });
    c.importAudio ({ r.track (20).clips.front().file });
    expect (dispatchUntil ([&] { return ! c.isImporting(); }) && r.track (21).clips.size() == 2
            && r.track (21).clips.back().fileChannels == 2 && ! r.track (21).stereo);
}

void PartnerTests::failures()
{
    beginTest ("a recorder buffer restart drains all completed device frames and places the take");
    Rig r;
    auto& c = r.c;
    r.directory.show ({ peer (2, "Voice") });
    r.arm (2);
    c.setRecArm (c.getSession().tracks.front().id, true);
    bool interrupted = false;
    c.onMessage = [&] (const auto& reason) { interrupted = reason.isNotEmpty(); };
    expect (c.record().isEmpty());
    r.chunk (r.raw (2));
    r.chunk (r.raw (2));
    r.mix.prepare (48000, 128);
    expect (dispatchUntil ([&] { return interrupted; }) && ! c.isRecording() && c.getPlayhead() == n * 2);
    expect (c.getSession().tracks.front().clips.size() == 1 && c.getSession().tracks.front().clips.front().length == n * 2);
    expect (r.track (2).clips.size() == 1 && matches (r.track (2).clips.front(), 0, 2, 2 * n, [&] (int ch, int i) {
        return (ch ? r.right : r.left)[i % n];
    }));

    beginTest ("a real failed disk write stops capture and retains only the previously readable PCM24 frames");
    c.setRecArm (c.getSession().tracks.front().id, false);
    interrupted = false;
    expect (c.record().isEmpty() && r.engine.takesInProgress().size() == 1);
    const auto path = r.engine.takesInProgress().front().second.file;
    const auto header = path.getSize();
    r.chunk (r.raw (2));
    expect (recording::checks::waitFor ([&] { return path.getSize() == header + n * 6; }, 5000));
    // Make only the next data write fail, leaving space for the writer's header update.
    // The handle is to this test's own disposable file. No real disk is filled.
    auto handle = CreateFileW (path.getFullPathName().toWideCharPointer(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    expect (handle != INVALID_HANDLE_VALUE);
    if (handle != INVALID_HANDLE_VALUE)
    {
        OVERLAPPED offset {};
        offset.Offset = static_cast<DWORD> (header + n * 6);
        const bool locked = LockFileEx (handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, n * 6, 0, &offset) != 0;
        expect (locked);
        if (locked)
        {
            r.chunk (r.raw (2));
            expect (dispatchUntil ([&] { return interrupted; }) && ! c.isRecording());
            UnlockFileEx (handle, 0, n * 6, 0, &offset);
        }
        CloseHandle (handle);
    }
    c.stop();
    expect (r.track (2).clips.size() == 2 && matches (r.track (2).clips.back(), n * 2, 2, n, [&] (int ch, int i) {
        return (ch ? r.right : r.left)[i];
    }));
    beginTest ("an unwritable recording location refuses opening and closing the window keeps a successful take");
    const auto blocked = r.temp.path.getChildFile ("NotAFolder");
    expect (blocked.replaceWithText ("unchanged"));
    expect (r.engine.record (0, blocked).isNotEmpty() && ! c.isRecording() && blocked.loadFileAsString() == "unchanged");
    const auto id = r.id (2);
    expect (c.record().isEmpty());
    r.chunk (r.raw (2));
    c.windowClosed();
    const auto* t = c.getSession().findTrack (id);
    expect (r.directory.active.empty() && ! c.isRecording() && t && ! t->recArm && t->clips.size() == 3
            && t->clips.back().file.existsAsFile());
}

static PartnerTests partnerTests;

// The 레코딩 window's partner tracks for a design review: PNGs only when LIVEMIX_PARTNER_SHOTS_DIR names a folder.
class PartnerShots final : public juce::UnitTest
{
public:
    PartnerShots() : UnitTest ("LiveMix Studio partner screenshots", "LiveMix") {}
    void runTest() override
    {
        beginTest ("the partner tracks as the window draws them, written only on request");
        const auto destination = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_PARTNER_SHOTS_DIR", {});
        if (destination.isEmpty())
        {
            expect (true);
            return;
        }
        const juce::File out (destination);
        expect (out.createDirectory().wasOk());

        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine mix ("Local\\LiveMix.PartnerShots." + juce::Uuid().toString());
        MixDocument doc (mix);
        mix.prepare (48000, n, juce::BigInteger (3));
        doc.applyToEngine();
        while (doc.getSession().channels.size() < 2)
            doc.addChannel();
        doc.renameChannel (doc.getSession().channels[0].id, juce::String::fromUTF8 ("메인 마이크"));
        doc.renameChannel (doc.getSession().channels[1].id, juce::String::fromUTF8 ("서브 마이크"));
        LiveMixLookAndFeel theme;
        Directory directory;   // outlives the window: closing it cancels the requests
        livemix::MainComponent main (doc, settings);
        main.setLookAndFeel (&theme);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        c.setPartnerDirectory (&directory);
        const auto folder = temp.path.getChildFile ("Session");
        expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
        window.open (&main);
        window.setSize (1200, 800);   // the size the window first opens at (StudioWindow firstWidth / firstHeight)

        // 하루 in the 합방 and coming in, 새벽 gone (its track stays), 봄비 on the web page, asked for and not come yet
        const auto haru = juce::String::fromUTF8 ("하루"), dawn = juce::String::fromUTF8 ("새벽"), rain = juce::String::fromUTF8 ("봄비");
        directory.show ({ peer (2, haru), peer (4, dawn) });
        directory.show ({ peer (2, haru), peer (3, rain, true) });
        const auto idOf = [&c] (const juce::String& nick)
        {
            for (const auto& t : c.getSession().tracks)
                if (t.partner && t.partner->nickname == nick) return t.id;
            return juce::Uuid::null();
        };
        c.setRecArm (c.getSession().tracks.front().id, true);
        c.setRecArm (idOf (haru), true);
        directory.set (2, PartnerStatus::receiving);
        c.setRecArm (idOf (rain), true);

        auto& content = *window.getContentComponent();
        auto* headers = dynamic_cast<StudioTrackHeaders*> (content.findChildWithID ("studio-headers"));
        auto* timeline = dynamic_cast<StudioTimeline*> (content.findChildWithID ("studio-timeline"));
        expect (headers != nullptr && timeline != nullptr && ! idOf (dawn).isNull());
        if (headers == nullptr || timeline == nullptr) return;

        juce::AudioBuffer<float> mic (2, n), playback (2, n);
        std::array<float, n> left {}, right {};
        for (int i = 0; i < n; ++i)
        {
            left[(size_t) i] = 0.42f * std::sin ((float) i * 0.3f);
            right[(size_t) i] = 0.36f * std::sin ((float) i * 0.3f + 0.5f);
            mic.setSample (0, i, 0.0f);
            mic.setSample (1, i, 0.0f);
        }
        const PartnerRawBlock haruRaw { 2, directory.active.at (2), 1, 2, n, left.data(), right.data(), true };
        for (int k = 0; k < 3; ++k)
        {
            StudioEngineTestAccess::chunk (mix.getStudio(), doc.getSession(), mic, { haruRaw, {} }, playback);
            headers->tick();
        }

        // a click on 새벽's dim ●: the status line says why
        int dawnRow = -1;
        for (int row = 0; row < (int) c.getSession().tracks.size(); ++row)
            if (c.getSession().tracks[(size_t) row].id == idOf (dawn)) dawnRow = row;
        const juce::Point<float> dot (38.0f, (float) timeline->laneTop (dawnRow) + 37.0f);
        const auto now = juce::Time::getCurrentTime();
        headers->mouseDown ({ juce::Desktop::getInstance().getMainMouseSource(), dot,
                              juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier), 1.0f, 0, 0, 0, 0,
                              headers, headers, now, dot, now, 1, false });

        {
            juce::Image image (juce::Image::ARGB, content.getWidth(), content.getHeight(), true, juce::SoftwareImageType());
            {
                juce::Graphics g (image);
                g.drawImageAt (content.createComponentSnapshot (content.getLocalBounds(), true, 1.0f, juce::SoftwareImageType()), 0, 0);
            }
            auto output = out.getChildFile ("partner_tracks.png").createOutputStream();
            if (output != nullptr) { output->setPosition (0); output->truncate(); }
            expect (output != nullptr && juce::PNGImageFormat().writeImageToStream (image, *output));
        }

        // a take in which 하루's raw line was gone for 0.4 s: the status line says so once the take stops
        c.setRecArm (idOf (rain), false);
        expect (c.record().isEmpty());
        for (int k = 0; k < 340; ++k)
        {
            const bool hole = k >= 20 && k < 320;   // 300 blocks of 64 frames = 0.4 s at 48 kHz
            StudioEngineTestAccess::chunk (mix.getStudio(), doc.getSession(), mic, { hole ? PartnerRawBlock {} : haruRaw, {} }, playback);
        }
        c.stop();
        headers->tick();
        {
            juce::Image image (juce::Image::ARGB, content.getWidth(), content.getHeight(), true, juce::SoftwareImageType());
            {
                juce::Graphics g (image);
                g.drawImageAt (content.createComponentSnapshot (content.getLocalBounds(), true, 1.0f, juce::SoftwareImageType()), 0, 0);
            }
            auto output = out.getChildFile ("partner_gap.png").createOutputStream();
            if (output != nullptr) { output->setPosition (0); output->truncate(); }
            expect (output != nullptr && juce::PNGImageFormat().writeImageToStream (image, *output));
        }

        // the recorder's own line drops: both partners' raw lines have a hole in the same take
        c.setRecArm (idOf (rain), true);
        directory.set (3, PartnerStatus::receiving);
        const PartnerRawBlock rainRaw { 3, directory.active.at (3), 1, 1, n, left.data(), nullptr, true };
        expect (c.record().isEmpty());
        for (int k = 0; k < 340; ++k)
        {
            const bool hole = k >= 20 && k < 320, rainHole = k >= 100 && k < 180;
            StudioEngineTestAccess::chunk (mix.getStudio(), doc.getSession(), mic,
                                           { hole ? PartnerRawBlock {} : haruRaw, rainHole ? PartnerRawBlock {} : rainRaw }, playback);
        }
        c.stop();
        headers->tick();
        {
            juce::Image image (juce::Image::ARGB, content.getWidth(), content.getHeight(), true, juce::SoftwareImageType());
            {
                juce::Graphics g (image);
                g.drawImageAt (content.createComponentSnapshot (content.getLocalBounds(), true, 1.0f, juce::SoftwareImageType()), 0, 0);
            }
            auto output = out.getChildFile ("partner_gap2.png").createOutputStream();
            if (output != nullptr) { output->setPosition (0); output->truncate(); }
            expect (output != nullptr && juce::PNGImageFormat().writeImageToStream (image, *output));
        }
        window.closeButtonPressed();
        c.setPartnerDirectory (nullptr);
    }
};

static PartnerShots partnerShots;

// The notice that a partner's raw line cut out belongs to its take: another session opened drops it, and a take ended
// by the close button shows it in LiveMix's window, the recording window being gone.
class PartnerNoticeTests final : public juce::UnitTest
{
public:
    PartnerNoticeTests() : UnitTest ("LiveMix Studio partner notice after the take", "LiveMix") {}
    void runTest() override
    {
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine mix ("Local\\LiveMix.PartnerNotice." + juce::Uuid().toString());
        MixDocument doc (mix);
        mix.prepare (48000, n, juce::BigInteger (3));
        doc.applyToEngine();
        Directory directory;   // outlives the window: closing it cancels the requests
        livemix::MainComponent main (doc, settings);
        main.setSafeMode (true);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        c.setPartnerDirectory (&directory);
        const auto folder = temp.path.getChildFile ("Session"), other = temp.path.getChildFile ("Other.lmrec");
        expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk() && SessionFile::save ({}, other).wasOk());
        window.open (&main);
        const auto haru = juce::String::fromUTF8 ("하루");
        directory.show ({ peer (2, haru) });
        auto* toolbar = dynamic_cast<StudioToolbar*> (i18nshots::findComponent (window, [] (juce::Component& component)
        {
            return dynamic_cast<StudioToolbar*> (&component) != nullptr;
        }));
        expect (toolbar != nullptr);
        if (toolbar == nullptr) return;

        std::array<float, n> left {}, right {};
        for (int i = 0; i < n; ++i)
        {
            left[(size_t) i] = (float) (i + 1) / 256.0f;
            right[(size_t) i] = -left[(size_t) i];
        }
        juce::AudioBuffer<float> mic (2, n), playback (2, n);
        mic.clear();
        // 30 blocks of 64 frames of 하루's raw line gone in a take: 0.04 s at 48 kHz
        const auto notice = trf ("녹음 중 상대 원음이 끊겼습니다. {0}", trf ("{0}({1}초)", haru, juce::String ("0.04")));
        const auto recordWithHole = [&]
        {
            juce::Uuid partner;
            for (const auto& t : c.getSession().tracks)
                if (t.partner) partner = t.id;
            c.setRecArm (partner, true);
            directory.set (2, PartnerStatus::receiving);
            const PartnerRawBlock raw { 2, directory.active.at (2), 1, 2, n, left.data(), right.data(), true };
            expect (c.record().isEmpty() && c.isRecording());
            for (int k = 0; k < 80; ++k)
            {
                const bool hole = k >= 20 && k < 50;
                StudioEngineTestAccess::chunk (mix.getStudio(), doc.getSession(), mic, { hole ? PartnerRawBlock {} : raw, {} }, playback);
            }
        };

        beginTest ("another session opened in the window drops the notice of the last session's take");
        recordWithHole();
        c.stop();
        expect (toolbar->getMessage() == notice, toolbar->getMessage());
        window.openFromCommandLine (other, &main);
        expect (window.isVisible() && c.getFile() == other && toolbar->getMessage().isEmpty(), toolbar->getMessage());

        beginTest ("a take ended by the close button: LiveMix's window shows its notice");
        recordWithHole();
        window.closeButtonPressed();
        expect (! window.isVisible() && ! c.isRecording());
        auto* shown = dynamic_cast<juce::Label*> (i18nshots::findComponent (main, [&notice] (juce::Component& component)
        {
            const auto* label = dynamic_cast<juce::Label*> (&component);
            return label != nullptr && label->getText() == notice;
        }));
        expect (shown != nullptr);
        c.setPartnerDirectory (nullptr);
    }
};

static PartnerNoticeTests partnerNoticeTests;
}
