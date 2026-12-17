#include "studio/StudioController.h"
#include "../livemix/src/ui/studio/StudioKeys.h"
#include "LiveMixSettings.h"
#include "LiveMixStudioEngineTestAccess.h"
#include "livemix017/r5/RecorderChecks.h"

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace gocue::tests::studioMarkers
{
using namespace livemix;
using namespace livemix::studio;
using Temp = recording::checks::Temp;

class StudioMarkerTests final : public juce::UnitTest
{
public:
    StudioMarkerTests() : UnitTest ("LiveMix Studio markers", "LiveMix") {}
    void runTest() override
    {
        edits();
        timeline();
        files();
        controller();
        transport();
        returnKeys();
    }

private:
    void edits();
    void timeline();
    void files();
    void controller();
    void transport();
    void returnKeys();
};

void StudioMarkerTests::edits()
{
    beginTest ("marker ids and stable order through insertion, rename, move and removal");
    Session s;
    const auto a = Edit::addMarker (s, 30, "A");
    const auto b = Edit::addMarker (s, 10, "B");
    const auto c = Edit::addMarker (s, 10, "C");
    expect (! a.isNull() && ! b.isNull() && ! c.isNull() && a != b && b != c && a != c);
    expect (s.markers == std::vector<Marker> { { b, 10, "B" }, { c, 10, "C" }, { a, 30, "A" } });
    expect (Edit::renameMarker (s, b, "Intro") && ! Edit::renameMarker (s, b, " Intro "));
    expect (Edit::moveMarker (s, a, 10) && ! Edit::moveMarker (s, a, 10));
    expect (s.markers == std::vector<Marker> { { b, 10, "Intro" }, { c, 10, "C" }, { a, 10, "A" } });
    expect (Edit::moveMarker (s, c, -7) && ! Edit::moveMarker (s, c, -1));
    expect (Edit::removeMarker (s, b) && ! Edit::removeMarker (s, b));
    expect (s.markers == std::vector<Marker> { { c, 0, "C" }, { a, 10, "A" } });
    expect (! Edit::moveMarker (s, b, 2) && ! Edit::renameMarker (s, b, "Gone"));

    beginTest ("blank names use the first free number starting at count plus one");
    Session names;
    const auto first = Edit::addMarker (names, 0);
    const auto second = Edit::addMarker (names, 1, " \t\r\n ");
    expect (names.markers == std::vector<Marker> { { first, 0, juce::String::fromUTF8 ("마커 1") },
                                                  { second, 1, juce::String::fromUTF8 ("마커 2") } });
    expect (Edit::removeMarker (names, first));
    Edit::addMarker (names, 2);
    expectEquals (names.markers.back().name, juce::String::fromUTF8 ("마커 3"));
    expect (! Edit::renameMarker (names, second, " \v\f") && names.markers.front().name == juce::String::fromUTF8 ("마커 2"));

    beginTest ("single-line names and the 100-character limit apply to both add and rename");
    const auto separators = juce::String::fromUTF8 ("  a\r\nb\rc\nd\te\vf\fg\xc2\x85h\u2028i\u2029j  ");
    const auto id = Edit::addMarker (names, 3, separators);
    expectEquals (names.markers.back().name, juce::String ("a b c d e f g h i j"));
    const auto hundred = juce::String::repeatedString (juce::String::fromUTF8 ("한日"), 50);
    expect (Edit::renameMarker (names, id, "  " + hundred + "Z"));
    expectEquals (names.markers.back().name, hundred);
    expect (Edit::renameMarker (names, id, " \tA\nB ") && names.markers.back().name == "A B");
}

void StudioMarkerTests::timeline()
{
    beginTest ("timeline floors seconds, changes format at one hour and preserves simultaneous markers");
    Temp temp;
    const auto file = temp.path.getChildFile ("timeline.txt");
    Session s;
    constexpr Frames hz = 48000;
    s.sampleRate = hz;
    expect (getMarkerTimeline (s).isEmpty());
    const auto empty = writeMarkerTimeline (s, file);
    expect (empty.failed() && empty.getErrorMessage().isNotEmpty() && ! file.exists());
    Edit::addMarker (s, 3600 * hz, juce::String::fromUTF8 ("転換"));
    Edit::addMarker (s, 0, juce::String::fromUTF8 ("시작"));
    Edit::addMarker (s, 5 * hz, "A");
    Edit::addMarker (s, 5 * hz, "B");
    Edit::addMarker (s, 3600 * hz - hz / 10, "End");
    Edit::addMarker (s, (12 * 3600 + 3 * 60 + 9) * hz, "Last");
    const auto expected = juce::String::fromUTF8 ("00:00 : 시작\r\n00:05 : A\r\n00:05 : B\r\n59:59 : End\r\n"
                                                   "1:00:00 : 転換\r\n12:03:09 : Last\r\n");
    expectEquals (getMarkerTimeline (s), expected);
    expect (file.replaceWithText ("old contents") && writeMarkerTimeline (s, file).wasOk());
    juce::MemoryBlock bytes;
    expect (file.loadFileAsData (bytes) && bytes == juce::MemoryBlock (expected.toRawUTF8(), expected.getNumBytesAsUTF8()));
    const auto blocked = file.getChildFile ("bad.txt");
    const auto failed = writeMarkerTimeline (s, blocked);
    expect (failed.failed() && failed.getErrorMessage().contains (blocked.getFullPathName()));

    beginTest ("all tracks share the earliest region start, including a fractional second");
    Session offset;
    offset.sampleRate = 44100;
    offset.tracks.resize (3);
    offset.tracks[0].clips.emplace_back().position = 20 * 44100;
    offset.tracks[2].clips.emplace_back().position = 12 * 44100 + 22050;
    Edit::addMarker (offset, 40 * 44100, "First");
    Edit::addMarker (offset, 10 * 44100, "Before");
    expectEquals (getMarkerTimeline (offset), juce::String ("00:00 : Before\r\n00:27 : First\r\n"));
}

void StudioMarkerTests::files()
{
    beginTest ("v4 round trip keeps ids, 64-bit frames, names and tie order");
    Temp temp;
    const auto file = temp.path.getChildFile ("session.lmrec");
    Session s, loaded;
    const auto last = Edit::addMarker (s, 48000LL * 3600 * 14, juce::String::fromUTF8 ("끝"));
    const auto a = Edit::addMarker (s, 50, "Intro");
    const auto b = Edit::addMarker (s, 50, "Scene 1");
    expect (SessionFile::save (s, file).wasOk());
    const auto root = juce::JSON::parse (file);
    expect (root["version"] == juce::var (4) && root["markers"].size() == 3
            && root["markers"][0]["id"].toString() == a.toString() && root["markers"][2]["position"].isInt64());
    expect (SessionFile::load (file, loaded).wasOk() && loaded.markers == s.markers);

    beginTest ("opening sorts the file stably and normalises marker names");
    auto edited = root.clone();
    edited["markers"][2].getDynamicObject()->setProperty ("position", 10);
    edited["markers"][2].getDynamicObject()->setProperty ("name", " \tOpen\nnow  ");
    expect (file.replaceWithText (juce::JSON::toString (edited)) && SessionFile::load (file, loaded).wasOk());
    expect (loaded.markers == std::vector<Marker> { { last, 10, "Open now" }, { a, 50, "Intro" }, { b, 50, "Scene 1" } });

    beginTest ("a malformed marker or a markers key before v4 rejects the whole file");
    const auto kept = loaded.markers;
    const auto reject = [&] (const auto& change)
    {
        auto bad = root.clone();
        change (*bad.getDynamicObject(), *bad["markers"][1].getDynamicObject());
        expect (file.replaceWithText (juce::JSON::toString (bad))
                && SessionFile::load (file, loaded).failed() && loaded.markers == kept);
    };
    for (int v : { 1, 2, 3 })
        reject ([&] (auto& obj, auto&) { obj.setProperty ("version", v); });
    reject ([] (auto& obj, auto&) { obj.removeProperty ("markers"); });
    reject ([] (auto& obj, auto&) { obj.setProperty ("markers", "bad"); });
    reject ([] (auto&, auto& m) { m.setProperty ("id", "broken"); });
    reject ([] (auto&, auto& m) { m.setProperty ("id", juce::Uuid::null().toString()); });
    reject ([&] (auto&, auto& m) { m.setProperty ("id", a.toString()); });
    reject ([] (auto&, auto& m) { m.setProperty ("position", -1); });
    reject ([] (auto&, auto& m) { m.setProperty ("position", 1.5); });
    reject ([] (auto&, auto& m) { m.setProperty ("position", "7"); });
    reject ([] (auto&, auto& m) { m.setProperty ("name", 1); });

    beginTest ("the last marker removed restores v2 or v3, and v4 still validates partner tracks");
    for (auto id : { a, b, last }) Edit::removeMarker (s, id);
    expect (SessionFile::save (s, file).wasOk());
    const auto v2 = juce::JSON::parse (file);
    expect (v2["version"] == juce::var (2) && ! v2.hasProperty ("markers"));
    std::vector<PartnerLink> links;
    syncPartnerTracks (s, { { 1, "Guest", false, true } }, links);
    const auto guest = Edit::addMarker (s, 800, "Guest");
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).wasOk()
            && loaded.markers == s.markers && loaded.tracks.front().partner == s.tracks.front().partner);
    auto v4 = juce::JSON::parse (file);
    expect (v4["version"] == juce::var (4));
    v4["tracks"][0]["partner"].getDynamicObject()->setProperty ("ordinal", 0);
    expect (file.replaceWithText (juce::JSON::toString (v4)) && SessionFile::load (file, loaded).failed());
    expect (Edit::removeMarker (s, guest) && SessionFile::save (s, file).wasOk());
    const auto v3 = juce::JSON::parse (file);
    expect (v3["version"] == juce::var (3) && ! v3.hasProperty ("markers") && SessionFile::load (file, loaded).wasOk());
}

namespace
{
constexpr int block = 64;
struct Rig
{
    Temp temp;
    LiveMixSettings settings { temp.path.getChildFile ("settings") };
    MixEngine mix { "Local\\LiveMix.Studio.Markers." + juce::Uuid().toString() };
    MixDocument doc { mix };
    StudioController c { mix.getStudio(), doc, settings };
    juce::AudioBuffer<float> mic { 2, block }, output { 2, block };

    Rig()
    {
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        doc.applyToEngine();
        mix.prepare (48000, block);
        c.windowOpened();
        if (c.saveAs (temp.path.getChildFile ("Show.lmrec")).failed()) throw std::runtime_error ("test session");
    }
    void chunk (float sample = 0)
    {
        for (int ch = 0; ch < 2; ++ch) std::fill_n (mic.getWritePointer (ch), block, sample);
        output.clear();
        StudioEngineTestAccess::chunk (mix.getStudio(), doc.getSession(), mic, {}, output);
    }
};
}

void StudioMarkerTests::controller()
{
    beginTest ("each marker command notifies once and undoes to the saved state, refusals leave redo intact");
    Rig r;
    auto& c = r.c;
    const auto& markers = c.getSession().markers;
    c.setPlayhead (48000);
    int changes = 0;
    c.onChanged = [&] { ++changes; };
    const auto id = c.addMarkerAtPlayhead();
    expect (changes == 1 && ! id.isNull() && c.isDirty() && markers.size() == 1 && markers.front().position == 48000);
    expect (c.undo() && ! c.isDirty() && markers.empty() && ! c.canUndo());
    expect (c.addMarker (-1).isNull() && ! c.removeMarker (id) && c.canRedo());
    expect (c.redo() && c.isDirty() && markers.front().id == id && c.save().wasOk() && ! c.isDirty());
    const auto saved = markers;
    changes = 0;
    expect (! c.renameMarker (id, "\t") && ! c.moveMarker (id, 48000) && changes == 0);
    expect (c.renameMarker (id, "Intro") && c.isDirty() && changes == 1);
    expect (c.moveMarker (id, 96000) && changes == 2);
    expect (c.removeMarker (id) && changes == 3 && markers.empty());
    expect (c.undo() && markers == std::vector<Marker> { { id, 96000, "Intro" } } && c.isDirty());
    expect (c.undo() && markers == std::vector<Marker> { { id, 48000, "Intro" } } && c.isDirty());
    expect (c.undo() && markers == saved && ! c.isDirty());
    expect (c.redo() && c.redo() && c.redo() && markers.empty() && c.isDirty());
    c.onChanged = {};

    beginTest ("only a marker rename triggers the next three-minute backup, without changing the session file");
    expect (c.open (c.getFile()).wasOk() && ! c.isDirty() && markers == saved);
    const juce::Time start (2026, 11, 17, 12, 0);
    const auto backups = r.temp.path.getChildFile ("Session File Backups");
    c.backupIfChanged (start);
    expect (! backups.exists() && c.renameMarker (id, "New"));
    c.backupIfChanged (start + juce::RelativeTime::minutes (3));
    c.backupIfChanged (start + juce::RelativeTime::minutes (6));
    const auto found = backups.findChildFiles (juce::File::findFiles, false, "*.lmrec");
    Session loaded;
    juce::File original;
    expect (found.size() == 1 && juce::JSON::parse (found[0])["version"] == juce::var (4)
            && SessionFile::load (found[0], loaded, &original).wasOk() && original == c.getFile() && loaded.markers == markers);
    expect (SessionFile::load (c.getFile(), loaded).wasOk() && loaded.markers == saved && c.isDirty());

    beginTest ("the suggested timeline file uses the session name and export folder");
    const auto text = c.getMarkerTimelineFile();
    expect (text == c.getExportFolder().getChildFile (juce::String::fromUTF8 ("Show 타임라인.txt")));
    expectEquals (c.getMarkerTimeline(), juce::String ("00:01 : New\r\n"));
    expect (c.writeMarkerTimeline (text).wasOk() && text.loadFileAsString() == c.getMarkerTimeline() && c.isDirty());

    beginTest ("markers follow the edit cursor in seconds when the device rate changes before the first take");
    r.mix.prepare (96000, block);
    expect (c.getPlayhead() == 96000 && markers.front().position == 96000);
    expectEquals (c.getMarkerTimeline(), juce::String ("00:01 : New\r\n"));
    c.setReturnToStart (true);
    c.setPlayhead (0);
    c.togglePlay();
    expect (c.locate (markers.front().position) && c.isPlaying());
    expect (c.undo() && markers.front().position == 96000 && ! c.isDirty());
    c.stop();
    expectEquals (c.getPlayhead(), Frames (96000));
}

void StudioMarkerTests::transport()
{
    beginTest ("locate sets the insertion point when stopped and leaves a running take untouched");
    Rig r;
    auto& c = r.c;
    const auto& s = c.getSession();
    const auto track = s.tracks.front().id;
    constexpr Frames start = 600000;
    c.setSelection ({ 100, 500, { track } });
    expect (c.locate (start) && ! c.isPlaying() && c.getPlayhead() == start
            && c.getSelection().start == start && c.getSelection().end == start && ! c.isDirty());
    c.setRecArm (track, true);
    expect (c.record().isEmpty() && c.isRecording());
    r.chunk (0.0625f);
    expect (! c.locate (0) && c.getPlayhead() == start + block && c.getSelection().start == start);
    const auto cue = c.addMarkerAtPlayhead();
    expect (! cue.isNull() && s.markers.size() == 1 && s.markers.front().position == start + block);
    expect (! c.canUndo() && ! c.undo() && ! c.canRedo() && ! c.redo());
    expect (c.renameMarker (cue, "Cue") && c.isRecording());
    const auto extra = c.addMarker (0, "Extra");
    expect (c.moveMarker (extra, 100) && c.removeMarker (extra) && c.isRecording());
    for (int i = 2; i <= 8; ++i) r.chunk (i / 16.0f);
    c.stop();

    beginTest ("stop places the take after marker edits, each with its own undo step");
    const auto placed = [&]
    {
        const auto& clips = s.tracks.front().clips;
        return clips.size() == 1 && clips.front().position == start && clips.front().length == 8 * block
            && clips.front().file.existsAsFile();
    };
    const std::vector<Marker> kept { { cue, start + block, "Cue" } };
    expect (placed() && s.markers == kept && c.getPlayhead() == start + 8 * block);
    expect (c.undo() && s.tracks.front().clips.empty() && s.markers == kept);
    expect (c.redo() && placed() && s.markers == kept);

    beginTest ("marker edits and history keep playing consecutive samples from the take");
    c.setReturnToStart (true);
    c.setPlayhead (start);
    c.togglePlay();
    const auto checkBlock = [&] (int i)
    {
        r.chunk();
        expect (c.isPlaying() && c.getPlayhead() == start + i * block && r.mix.getStudio().getPosition() == c.getPlayhead());
        expectEquals (r.output.getSample (0, 0), i / 16.0f);
    };
    checkBlock (1);
    const auto live = c.addMarkerAtPlayhead();
    expect (s.markers.size() == 2 && s.markers.back().id == live && s.markers.back().position == start + block);
    checkBlock (2);
    expect (c.renameMarker (live, "Live"));
    checkBlock (3);
    expect (c.moveMarker (live, 100));
    checkBlock (4);
    expect (c.removeMarker (live));
    checkBlock (5);
    expect (c.undo() && s.markers.front().id == live);
    checkBlock (6);
    expect (c.redo() && s.markers == kept);
    checkBlock (7);

    beginTest ("locate continues from the marker and becomes the new playback origin");
    expect (c.locate (s.markers.front().position) && c.isPlaying() && c.getPlayhead() == start + block);
    checkBlock (2);
    c.stop();
    expect (c.getPlayhead() == start + block && c.getSelection().start == start + block);
    c.setReturnToStart (false);
    c.togglePlay();
    expect (c.locate (start + 4 * block));
    checkBlock (5);
    c.stop();
    expect (c.getPlayhead() == start + 5 * block);

    beginTest ("locate cannot move the cursor while a partner take is being finalised");
    struct Guest final : PartnerDirectory
    {
        std::vector<PartnerPeer> peers() const override { return { { 1, "Guest", false, true, PartnerStatus::readyToArm, 1, 1 } }; }
        std::uint64_t request (std::uint32_t) override { return 1; }
        void stop (std::uint32_t, std::uint64_t) override {}
        PartnerRequestState state (std::uint32_t, std::uint64_t) const override
        {
            return { PartnerStatus::receiving, PartnerFailure::none, 1 };
        }
    } guest;
    c.setPartnerDirectory (&guest);
    c.setRecArm (track, false);
    c.setRecArm (s.tracks.back().id, true);
    expect (c.record().isEmpty() && c.isRecording());
    r.chunk();
    const auto atStop = c.getPlayhead();
    c.stopTransport();
    expect (! c.isRecording() && ! c.locate (0) && c.getPlayhead() == atStop && s.tracks.back().clips.empty());
    c.stop();
    expect (s.tracks.back().clips.size() == 1 && c.locate (0));
    c.setPartnerDirectory (nullptr);
}

void StudioMarkerTests::returnKeys()
{
    beginTest ("the message-thread hook separates posted main and extended Return keydowns");
    StudioReturnKeyHook hook;
    expect (! hook.lastReturnWasNumberPad());
   #if JUCE_WINDOWS
    const auto window = CreateWindowExW (0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    expect (window != nullptr);
    if (! window) return;
    for (auto key : { WM_KEYDOWN, WM_SYSKEYDOWN })
        for (bool extended : { true, false })
        {
            const LPARAM flags = 1 | (0x1c << 16) | (extended ? 1 << 24 : 0);
            MSG msg {};
            expect (PostMessageW (window, key, VK_RETURN, flags) && PeekMessageW (&msg, window, key, key, PM_REMOVE));
            DispatchMessageW (&msg);
            expect (hook.lastReturnWasNumberPad() == extended);
        }
    DestroyWindow (window);
   #endif
}

static StudioMarkerTests studioMarkerTests;
}
