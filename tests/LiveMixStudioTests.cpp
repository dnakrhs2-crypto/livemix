#include "studio/StudioController.h"
#include "ui/studio/StudioExportWindow.h"
#include "MixDocument.h"
#include "LiveMixSettings.h"
#include "Localisation.h"
#include "CollabTransport.h"
#include "TestGainPlugin.h"
#include "livemix017/r5/RecorderChecks.h"
#include "lm_obs_protocol.h"
#include <cstring>
#include <set>
#include <windows.h>

namespace gocue::tests::studioTests
{
using namespace livemix;
using namespace livemix::studio;
using Temp = recording::checks::Temp;
namespace
{
Clip clipAt (Frames at, Frames length, Frames source = 0)
{
    Clip c;
    c.position = at; c.length = length; c.sourceStart = source; c.fileLength = source + length + 10;
    c.name = "Take";
    return c;
}
bool valid (const Session& s)
{
    std::set<juce::Uuid> ids;
    for (const auto& t : s.tracks)
    {
        Frames end = 0;
        for (const auto& c : t.clips)
        {
            if (! ids.insert (c.id).second || c.position < end || c.length <= 0 || c.sourceStart < 0
                || c.sourceStart + c.length > c.fileLength || c.fadeIn < 0 || c.fadeOut < 0 || c.fadeIn + c.fadeOut > c.length)
                return false;
            end = c.end();
        }
    }
    return true;
}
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
Clip wave (const juce::File& folder, const juce::String& name, float l, float r, int channels, int n, double rate = 48000)
{
    auto c = clipAt (0, n);
    c.file = folder.getChildFile (name + ".wav");
    c.name = name;
    c.fileChannels = channels;
    c.fileLength = n;
    juce::WavAudioFormat format;
    std::unique_ptr<juce::OutputStream> stream (c.file.createOutputStream());
    auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions().withNumChannels (channels)
        .withBitsPerSample (24).withSampleRate (rate));
    juce::AudioBuffer<float> data (channels, n);
    for (int ch = 0; ch < channels; ++ch) std::fill_n (data.getWritePointer (ch), n, ch == 0 ? l : r);
    if (! writer || ! writer->writeFromAudioSampleBuffer (data, 0, n)) throw std::runtime_error ("test wave");
    return c;
}
std::unique_ptr<juce::AudioFormatReader> readWave (const juce::File& file)
{
    juce::WavAudioFormat wav;
    auto stream = file.createInputStream();
    if (! stream) return {};
    return std::unique_ptr<juce::AudioFormatReader> (wav.createReaderFor (stream.release(), true));
}
juce::AudioBuffer<float> decoded (juce::AudioFormatReader& reader)
{
    juce::AudioBuffer<float> samples (static_cast<int> (reader.numChannels), static_cast<int> (reader.lengthInSamples));
    reader.read (&samples, 0, samples.getNumSamples(), 0, true, true);
    return samples;
}
juce::String mapping() { return "Local\\LiveMix.Studio." + juce::Uuid().toString(); }

bool packetEquals (const collab::Header& h, const uint8_t* payload, float left, float right)
{
    std::array<float, 2 * collab::framesPerPacket> data;
    collab::unpackPcm24 (payload, data.data(), h.frames);
    for (unsigned i = 0; i < h.frames; ++i)
        if (std::abs (data[2 * i] - left) > 1.0e-6f || std::abs (data[2 * i + 1] - right) > 1.0e-6f)
            return false;
    return true;
}

struct RecordingSession
{
    Temp temp;
    LiveMixSettings settings { temp.path.getChildFile ("settings") };
    const juce::String ringName = mapping();
    MixEngine mix { ringName };
    MixDocument doc { mix };
    StudioController control { mix.getStudio(), doc, settings };

    RecordingSession()
    {
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getChildFile ("recordings").getFullPathName().toStdString() });
        doc.renameChannel (doc.getSession().channels.front().id, "Vocal");
        doc.applyToEngine();
        mix.prepare (48000, 64);
    }
    void render()
    {
        std::array<float, 64> mic;
        mic.fill (0.25f);
        const float* inputs[] { mic.data() };
        juce::AudioBuffer<float> out (2, 64);
        mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 2, 64);
    }
    // every session opens with all ● off (gom 2026-12-10): arm the mic first
    void arm()
    {
        control.syncChannels();
        control.setRecArm (control.getSession().tracks.front().id, true);
    }
    bool take()
    {
        arm();
        if (control.record().isNotEmpty()) return false;
        render();
        control.stop();
        return true;
    }
    const std::vector<Clip>& clips() const { return control.getSession().tracks.front().clips; }
};

struct ObsRing
{
    explicit ObsRing (const juce::String& name)
    {
        handle = OpenFileMappingW (FILE_MAP_READ, FALSE, name.toWideCharPointer());
        if (handle) header = static_cast<const lm_obs_ring_header*> (MapViewOfFile (handle, FILE_MAP_READ, 0, 0, 0));
    }
    ~ObsRing() { if (header) UnmapViewOfFile (header); if (handle) CloseHandle (handle); }
    bool silent() const
    {
        if (! header) return false;
        const auto n = lm_obs_load_acquire (&header->write_frames);
        const auto* pcm = reinterpret_cast<const float*> (reinterpret_cast<const char*> (header) + header->data_offset);
        return n > 0 && std::all_of (pcm, pcm + 2 * std::min<int64_t> (n, LM_OBS_CAPACITY_FRAMES), [] (float v) { return v == 0; });
    }
    HANDLE handle = nullptr;
    const lm_obs_ring_header* header = nullptr;
};
// The split device's staging pair before its independent output callback, exercised offline.
template <typename Tag, typename Tag::Type field> struct Field { friend typename Tag::Type member (Tag) { return field; } };
struct Split { using Type = std::atomic<bool> MixEngine::*; friend Type member (Split); };
struct StereoOnly { using Type = std::atomic<bool> MixEngine::*; friend Type member (StereoOnly); };
struct Stage { using Type = juce::AudioBuffer<float> MixEngine::*; friend Type member (Stage); };
template struct Field<Split, &MixEngine::splitMonitor>;
template struct Field<StereoOnly, &MixEngine::stereoOutputsOnly>;
template struct Field<Stage, &MixEngine::monitorStage>;
}

class StudioTests final : public juce::UnitTest
{
public:
    using Group = void (StudioTests::*)();
    StudioTests (const char* name, Group g) : UnitTest ("LiveMix Studio " + juce::String (name), "LiveMix"), group (g) {}
    void runTest() override { (this->*group)(); }

    void edits()
    {
        beginTest ("split and clear keep source offsets, outer fades and later timeline positions");
        Session s; s.tracks.resize (3);
        const auto a = s.tracks[0].id, b = s.tracks[1].id, d = s.tracks[2].id;
        auto original = clipAt (10, 40, 5);
        original.fadeIn = 9; original.fadeOut = 12;
        s.tracks[0].clips = { original, clipAt (70, 10) };
        s.tracks[1].clips = { clipAt (13, 8) };
        const auto before = s;
        expect (Edit::split (s, { 15, 41, { a } }) && valid (s));
        const auto& clips = s.tracks[0].clips;
        expect (clips.size() == 4);
        if (clips.size() != 4) return;
        expect (clips[0].id == original.id && clips[0].fadeIn == 5 && clips[0].fadeOut == 0);
        expect (clips[1].fadeIn == 0 && clips[1].fadeOut == 0 && clips[1].sourceStart == 10);
        expect (clips[2].fadeIn == 0 && clips[2].fadeOut == 9);
        s = before;
        const Selection range { 12, 30, { a, b } };
        Clipboard board = Edit::copy (s, range);
        expect (board.length == 18 && board.tracks.size() == 2 && board.tracks[1][0].position == 1);
        expect (Edit::cut (s, range, board) && valid (s));
        expect (s.tracks[0].clips[1].position == 30 && s.tracks[0].clips.back().position == 70 && s.tracks[1].clips.empty());
        expect (s.tracks[0].clips[0].fadeOut == 0 && s.tracks[0].clips[1].fadeIn == 0);
        expect (Edit::remove (s, { 33, 34, { a } }) && valid (s));
        expect (s.tracks[0].clips[2].position == 34);

        beginTest ("paste overwrites the clipboard span, maps rows downwards and drops rows beyond the last");
        s.tracks[1].clips = { clipAt (0, 90) };
        s.tracks[2].clips = { clipAt (0, 90) };
        expect (Edit::paste (s, board, { 25, 25, { b } }) && valid (s));
        expect (s.tracks[1].clips.size() == 3 && s.tracks[1].clips[1].position == 25 && s.tracks[1].clips[2].position == 43);
        expect (s.tracks[2].clips.size() == 3 && s.tracks[2].clips[1].position == 26 && s.tracks[2].clips[1].length == 8);
        expect (Edit::paste (s, board, { 5, 5, { d } }) && valid (s));
        expect (s.tracks.size() == 3);

        beginTest ("move, trim, fade and punch-in respect neighbours and preserve a gap");
        s = before;
        const auto later = s.tracks.front().clips.back().id;
        expect (Edit::moveClip (s, later, 20) && valid (s));
        expect (s.tracks[0].clips.size() == 3 && s.tracks[0].clips[2].position == 30);
        expect (Edit::moveClip (s, later, -100) && valid (s) && s.findClip (later).second->position == 0);
        expect (! Edit::trimEnd (s, later, 99) && valid (s));
        expect (Edit::trimStart (s, original.id, 13) && valid (s));
        expect (Edit::trimStart (s, original.id, -10) && valid (s) && s.findClip (original.id).second->position == 10);
        expect (Edit::setFades (s, later, 3, 5) && valid (s));
        expect (Edit::setFades (s, later, 200, 5) && valid (s) && s.findClip (later).second->fadeIn == 5);
        auto take = clipAt (5, 32);
        expect (Edit::placeTake (s, a, take) && valid (s));
        expect (s.findClip (later).second->length == 5 && s.findClip (original.id).second == nullptr);
        expect (Edit::trimEnd (s, take.id, 0) && valid (s) && ! s.findClip (take.id).second);
        s.tracks[0].clips = { clipAt (20, 10, 4) };
        const auto only = s.tracks[0].clips.front().id;
        expect (Edit::trimStart (s, only, 0) && valid (s) && s.findClip (only).second->position == 16);
        expect (Edit::trimEnd (s, only, 100) && valid (s) && s.findClip (only).second->end() == 40);
        expect (Edit::trimStart (s, only, 99) && valid (s) && ! s.findClip (only).second);

        beginTest ("whole-session undo and redo, redo invalidation and 200-step limit");
        History history;
        for (int i = 0; i < 201; ++i) { s.playhead = i; history.push (s); }
        s.playhead = 201;
        for (int i = 0; i < 200; ++i) history.undo (s);
        expect (s.playhead == 1 && ! history.canUndo() && history.canRedo());
        expect (history.redo (s) && s.playhead == 2);
        history.push (s);
        expect (! history.canRedo());
    }

    void files()
    {
        beginTest ("JSON v2 round-trips audio paths, track controls and edit coordinates");
        Temp temp;
        const auto dir = temp.path.getChildFile ("session");
        dir.createDirectory();
        const auto file = dir.getChildFile ("Voice.lmrec");
        Session s; s.sampleRate = 44100; s.playhead = 23; s.tracks.resize (1);
        auto& track = s.tracks.front(); track.name = "Vocal"; track.stereo = true; track.recArm = false; track.solo = true;
        auto a = clipAt (11, 8, 3), b = clipAt (54, 17);
        a.file = dir.getChildFile ("Audio Files/a.wav"); a.fileChannels = 2; a.fadeOut = 5;
        b.file = temp.path.getChildFile ("external.wav");
        track.clips = { a, b };
        expect (SessionFile::save (s, file).wasOk());
        const auto json = juce::JSON::parse (file);
        const auto clips = json["tracks"][0]["clips"];
        expect (clips[0]["file"].toString() == "Audio Files/a.wav");
        expect (juce::File::isAbsolutePath (clips[1]["file"].toString()));
        Session loaded;
        expect (SessionFile::load (file, loaded).wasOk());
        auto* t = loaded.findTrack (track.id);
        expect (t && t->solo && ! t->recArm && t->stereo && t->name == track.name);
        if (! t || t->clips.size() != 2) return;
        expect (t->clips[0].file == a.file && t->clips[0].id == a.id && t->clips[1].file == b.file);
        expect (t->clips[0].sourceStart == 3 && t->clips[0].fadeOut == 5 && loaded.playhead == 23 && loaded.sampleRate == 44100);

        beginTest ("v1 tracks take their identity from the mic and keep their regions");
        auto legacy = json.clone();
        legacy.getDynamicObject()->setProperty ("version", 1);
        legacy["tracks"][0].getDynamicObject()->removeProperty ("id");
        legacy["tracks"][0].getDynamicObject()->removeProperty ("duplicateNumber");
        expect (file.replaceWithText (juce::JSON::toString (legacy)) && SessionFile::load (file, loaded).wasOk());
        expect (loaded.tracks.size() == 1 && loaded.tracks[0].id == track.channelId
                && loaded.tracks[0].channelId == track.channelId && loaded.tracks[0].duplicateNumber == 0
                && loaded.findClip (a.id).first == &loaded.tracks[0]);
        beginTest ("invalid version, broken JSON and invalid clip bounds leave the current session intact");
        auto wrong = juce::JSON::parse (file);
        wrong.getDynamicObject()->setProperty ("version", Session::version + 1);
        file.replaceWithText (juce::JSON::toString (wrong));
        expect (SessionFile::load (file, loaded).failed() && loaded.findClip (a.id).second != nullptr);
        file.replaceWithText ("{");
        expect (SessionFile::load (file, loaded).failed());
        auto broken = json;
        broken["tracks"][0]["clips"][0].getDynamicObject()->setProperty ("length", -1);
        file.replaceWithText (juce::JSON::toString (broken));
        expect (SessionFile::load (file, loaded).failed() && loaded.playhead == 23);
        expect (Edit::remove (loaded, { 0, loaded.length(), { track.id } }) && loaded.length() == 0);
        expect (SessionFile::save (loaded, file).wasOk() && SessionFile::load (file, loaded).wasOk()
                && loaded.rateEstablished && loaded.sampleRate == 44100);
    }

    void channels()
    {
        beginTest ("channel order, names, widths and arms follow the mixer; new tracks come in with ● off; removed channels retain their takes");
        Session s;
        ChannelInfo a { {}, "A", false }, b { {}, "B", true }, c { {}, "C", false };
        expect (syncTracks (s, { a, b }) && ! s.tracks[0].recArm && ! s.tracks[1].recArm && s.tracks[1].stereo);
        s.tracks[0].recArm = true;
        s.tracks[0].clips.push_back (clipAt (0, 12));
        a.name = "Mic"; a.stereo = true;
        expect (syncTracks (s, { b, a }) && s.tracks[1].name == a.name && s.tracks[1].stereo && s.tracks[1].recArm);
        expect (syncTracks (s, { c, b }) && ! s.tracks[0].recArm && ! s.tracks.back().hasChannel && s.tracks.back().clips.size() == 1);
        expect (! syncTracks (s, { c, b }));
        expect (syncTracks (s, { a, c, b }) && s.tracks[0].hasChannel && s.tracks[0].recArm && s.tracks[0].clips.size() == 1);
        std::vector<ChannelInfo> live (9);
        expect (syncTracks (s, live) && s.tracks.size() == MixSession::maxChannels + 3);
        expect (std::count_if (s.tracks.begin(), s.tracks.end(), [] (const auto& t) { return t.hasChannel; }) == 8);
    }

    void peaks()
    {
        beginTest ("live partial buckets, separate stereo extrema, finished cache and changed WAV on disk");
        Temp temp;
        auto c = wave (temp.path, "peaks", -0.25f, 0.5f, 2, 513);
        PeakStore store;
        std::vector<float> low, high;
        int changes = 0;
        bool onMessageThread = true;
        store.onChange = [&] { ++changes; onMessageThread &= juce::MessageManager::getInstance()->isThisTheMessageThread(); };
        expect (! store.get (c.file, 0, 513, 2, 1, low, high));
        expect (dispatchUntil ([&] { return changes && store.get (c.file, 0, 513, 2, 1, low, high); }));
        expect (low == std::vector<float> ({ 0.5f, 0.5f }) && high == low);
        std::vector<float> left (300, 0.25f), right (300, -0.5f);
        left[255] = -0.75f; left[256] = 0.875f;
        store.appendLive (c.file, 2, 0, left.data(), right.data(), 173);
        store.appendLive (c.file, 2, 173, left.data() + 173, right.data() + 173, 127);
        expect (store.get (c.file, 0, 256, 1, 0, low, high) && low[0] == -0.75f && high[0] == 0.25f);
        expect (store.get (c.file, 256, 44, 1, 0, low, high) && low[0] == 0.25f && high[0] == 0.875f);
        store.finishLive (c.file);
        expect (store.get (c.file, 0, 300, 1, 1, low, high) && low[0] == -0.5f && high[0] == -0.5f);
        c.file.deleteFile();
        wave (temp.path, "peaks", 0.125f, 0, 1, 1024);
        expect (! store.get (c.file, 0, 300, 1, 0, low, high));
        expect (dispatchUntil ([&] { return store.get (c.file, 0, 300, 1, 0, low, high); }) && high[0] == 0.125f && onMessageThread);
        { PeakStore shortLived; shortLived.appendLive (c.file, 1, 0, left.data(), nullptr, 30); }
        dispatchUntil ([] { return true; });

        beginTest ("closer than the peaks: the samples themselves across blocks and channels, none past the end or while recording, again when rewritten");
        const auto file = temp.path.getChildFile ("samples.wav");
        const auto write = [&] (float sign)
        {
            juce::WavAudioFormat format;
            std::unique_ptr<juce::OutputStream> stream (file.createOutputStream());
            if (stream == nullptr) return false;
            auto* raw = dynamic_cast<juce::FileOutputStream*> (stream.get());
            if (raw == nullptr || ! raw->setPosition (0) || raw->truncate().failed()) return false;
            auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions().withNumChannels (2)
                .withBitsPerSample (24).withSampleRate (48000));
            juce::AudioBuffer<float> data (2, 20000);
            for (int i = 0; i < 20000; ++i)
            {
                data.setSample (0, i, sign * (float) (i % 4096) / 8192.0f);
                data.setSample (1, i, -sign * (float) (i % 1024) / 2048.0f);
            }
            return writer != nullptr && writer->writeFromAudioSampleBuffer (data, 0, 20000);
        };
        const auto exact = [] (const std::vector<float>& got, int first, float sign, int period, float scale)
        {
            bool same = true;
            for (size_t i = 0; i < got.size(); ++i)
                same &= std::abs (got[i] - sign * (float) ((first + (int) i) % period) / scale) <= 1.0f / 8388608;
            return same;
        };
        expect (write (1.0f));
        PeakStore close;
        std::vector<float> got;
        expect (close.readSamples (file, 8000, 500, 0, got) && got.size() == 500 && exact (got, 8000, 1.0f, 4096, 8192.0f),
                "left, across the 8192-frame block edge");
        expect (close.readSamples (file, 19900, 100, 1, got) && exact (got, 19900, -1.0f, 1024, 2048.0f), "right, up to the last frame");
        expect (! close.readSamples (file, 19950, 100, 0, got) && ! close.readSamples (file, -1, 10, 0, got));
        const auto mono = wave (temp.path, "mono", 0.5f, 0, 1, 100);
        expect (close.readSamples (mono.file, 0, 100, 0, got) && got[99] == 0.5f && ! close.readSamples (mono.file, 0, 100, 1, got));
        std::array<float, 64> silence {};
        close.appendLive (file, 2, 0, silence.data(), silence.data(), 64);
        expect (! close.readSamples (file, 0, 64, 0, got), "a take still recording draws from its live peaks");
        close.finishLive (file);
        expect (close.readSamples (file, 0, 64, 0, got) && exact (got, 0, 1.0f, 4096, 8192.0f));
        expect (write (-1.0f) && file.setLastModificationTime (juce::Time::getCurrentTime() + juce::RelativeTime::seconds (5)));
        expect (close.readSamples (file, 8000, 500, 0, got) && exact (got, 8000, -1.0f, 4096, 8192.0f), "a rewritten file is read again");
    }
    void duplicateEdits();
    void duplicateFiles();
    void duplicateMedia();
    void deviceTracks();
    void deviceInputs();
    void reopenArmedInputs();
    void mixerStereoPairs();
    void duplicateOfflineTracks();
    void overdub();
    void engine();
    void exports();
    void soloBounce();
    void controller();
    void takeNumbers();
    void firstSave();
    void saveRollback();
    void savedCopy();
    void recordingEdits();
    void deviceRate();
    void punchIn();
    void folders();
    void backups();
    void heightsAndStop();
    void imports();
private:
    Group group;
};

void StudioTests::duplicateEdits()
{
    beginTest ("a duplicate shares each source file, copies the region edits and starts unarmed below its siblings");
    Temp temp;
    Session s;
    ChannelInfo mic { {}, juce::String::fromUTF8 ("메인 마이크"), true }, room { {}, "Room", false };
    syncTracks (s, { mic, room });
    auto guide = wave (temp.path, "Guide", 0.25f, -0.5f, 2, 64);
    guide.sourceStart = 4; guide.length = 20; guide.fadeIn = 3; guide.fadeOut = 6;
    auto later = guide;
    later.id = juce::Uuid(); later.position = 45; later.name = "Chorus";
    auto& own = s.tracks.front();
    own.clips = { guide, later };
    own.height = 131;
    own.recArm = own.solo = own.mute = true;
    expect (own.id == mic.id && own.kind() == TrackKind::channel && ! Edit::deleteTrack (s, mic.id));
    const auto two = Edit::duplicateTrack (s, mic.id);
    expect (! two.isNull() && s.tracks.size() == 3 && s.tracks[1].id == two && s.tracks[2].id == room.id);
    if (! s.findTrack (two)) return;
    const auto& copy = *s.findTrack (two);
    expect (copy.kind() == TrackKind::channelDuplicate && copy.channelId == mic.id && copy.duplicateNumber == 2 && copy.name == mic.name + " 2");
    expect (copy.stereo && copy.hasChannel && copy.height == 131 && ! copy.recArm && ! copy.solo && ! copy.mute);
    expect (copy.clips.size() == 2 && valid (s));
    if (copy.clips.size() != 2) return;
    for (size_t i = 0; i < copy.clips.size(); ++i)
    {
        const auto& a = s.tracks[0].clips[i];
        const auto& b = copy.clips[i];
        expect (a.id != b.id && a.file == b.file && a.fileChannels == b.fileChannels && a.fileLength == b.fileLength
                && a.sourceStart == b.sourceStart && a.length == b.length && a.position == b.position
                && a.fadeIn == b.fadeIn && a.fadeOut == b.fadeOut && a.name == b.name);
    }
    s.findTrack (two)->height = 172;
    History history;
    history.push (s);
    const auto three = Edit::duplicateTrack (s, two);
    expect (! three.isNull() && three != two && s.tracks.size() == 4 && s.tracks[2].id == three
            && s.tracks[2].name == mic.name + " 3" && s.tracks[2].height == 172 && s.tracks[3].id == room.id);
    expect (history.undo (s) && ! s.findTrack (three) && s.findTrack (two));
    expect (history.redo (s) && s.findTrack (three) && ! s.findTrack (three)->recArm);

    beginTest ("cut, paste and split on a duplicate leave its sibling's overlapping region intact");
    Clipboard board;
    history.push (s);
    expect (Edit::cut (s, { 0, 20, { mic.id } }, board) && s.tracks[0].clips.size() == 1
            && s.findTrack (two)->clips.front().length == 20 && history.undo (s));
    expect (Edit::cut (s, { 2, 8, { two } }, board) && Edit::paste (s, board, { 30, 30, { two } }));
    expect (Edit::split (s, { 33, 33, { two } }) && valid (s));
    const auto& pieces = s.findTrack (two)->clips;
    expect (pieces.size() == 5 && pieces[2].position == 30 && pieces[2].sourceStart == 6
            && pieces[3].position == 33 && pieces[3].sourceStart == 9 && pieces[3].length == 3);
    expect (s.tracks[0].clips.size() == 2 && s.tracks[0].clips[0].id == guide.id && s.tracks[0].clips[0].length == 20);

    beginTest ("numbers are reused without reordering siblings; renamed, removed and returning mics move as groups");
    expect (Edit::deleteTrack (s, two));
    const auto reused = Edit::duplicateTrack (s, three);
    expect (! reused.isNull() && reused != two && s.tracks[2].id == reused && s.tracks[2].name == mic.name + " 2");
    mic.name = "Booth"; mic.stereo = false;
    expect (syncTracks (s, { room, mic }) && s.tracks[0].id == room.id && s.tracks[1].id == mic.id
            && s.tracks[2].id == three && s.tracks[2].name == "Booth 3" && ! s.tracks[2].stereo
            && s.tracks[3].id == reused && s.tracks[3].name == "Booth 2" && ! syncTracks (s, { room, mic }));
    expect (syncTracks (s, { mic, room }) && syncTracks (s, { room }) && s.tracks[0].id == room.id
            && s.tracks[1].id == mic.id && s.tracks[2].id == three && s.tracks[3].id == reused
            && std::none_of (s.tracks.begin() + 1, s.tracks.end(), [] (const Track& t) { return t.hasChannel; }));
    expect (Edit::duplicateTrack (s, three).isNull() && ! Edit::deleteTrack (s, mic.id) && Edit::deleteTrack (s, reused));
    expect (syncTracks (s, { mic, room }) && s.tracks[1].id == three && s.tracks[1].hasChannel && s.tracks[0].clips[0].id == guide.id);
}

void StudioTests::duplicateFiles()
{
    beginTest ("session and backup keep distinct track ids, the shared input, duplicate numbers and clip ownership");
    Temp temp;
    const auto file = temp.path.getChildFile ("Dubs.lmrec");
    ChannelInfo mic { {}, "Mic", false };
    Session s;
    syncTracks (s, { mic });
    const auto two = Edit::duplicateTrack (s, mic.id);
    const auto three = Edit::duplicateTrack (s, mic.id);
    const auto take = wave (temp.path, "Mic 2_01", 0.25f, 0, 1, 64);
    expect (Edit::placeTake (s, two, take));
    const juce::Time stamp (2026, 11, 10, 10, 0);
    const auto backup = temp.path.getChildFile ("Session File Backups/Dubs.bak." + stamp.formatted ("%Y-%m-%d_%H-%M-%S") + ".lmrec");
    expect (SessionFile::save (s, file).wasOk() && SessionFile::backup (s, file, stamp).wasOk());
    Session loaded;
    for (const auto& path : { file, backup })
    {
        const auto json = juce::JSON::parse (path);
        const auto row = json["tracks"][1];
        expect (json["version"] == juce::var (2) && row["id"].toString() == two.toString()
                && row["channelId"].toString() == mic.id.toString() && row["duplicateNumber"] == juce::var (2));
        juce::File original;
        expect (SessionFile::load (path, loaded, &original).wasOk() && original == file);
        const auto* lane = loaded.findTrack (two);
        expect (loaded.tracks.size() == 3 && loaded.tracks[2].id == three && lane && lane->channelId == mic.id
                && lane->duplicateNumber == 2 && lane->name == "Mic 2" && lane->clips.size() == 1
                && lane->clips[0].id == take.id && lane->clips[0].file == take.file);
    }

    beginTest ("reject duplicate track ids, a second primary and repeated numbers within a channel");
    const auto saved = juce::JSON::parse (file);
    const auto rejects = [&] (int row, const char* field, const juce::var& value)
    {
        auto bad = saved.clone();
        bad["tracks"][row].getDynamicObject()->setProperty (field, value);
        return file.replaceWithText (juce::JSON::toString (bad)) && SessionFile::load (file, loaded).failed();
    };
    expect (rejects (2, "id", two.toString()));
    expect (rejects (1, "duplicateNumber", 0));
    expect (rejects (2, "duplicateNumber", 2));
    expect (loaded.findClip (take.id).first == loaded.findTrack (two));

    beginTest ("24 duplicates leave room for all eight current mics and retained tracks still reopen");
    std::vector<ChannelInfo> live (MixSession::maxChannels);
    live.front() = mic;
    for (int i = 2; i < Session::maxAddedTracks; ++i)
        expect (! Edit::duplicateTrack (s, mic.id).isNull());
    expect (Edit::duplicateTrack (s, two).isNull());
    expect (syncTracks (s, live) && s.tracks.size() == MixSession::maxChannels + Session::maxAddedTracks
            && s.tracks[24].duplicateNumber == 25);
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).wasOk() && loaded.tracks.size() == 32);
    live.front().id = juce::Uuid();
    expect (syncTracks (s, live) && ! s.findTrack (two)->hasChannel && Edit::duplicateTrack (s, live.front().id).isNull());
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).wasOk() && loaded.tracks.size() == 33);
    auto excess = s;
    excess.tracks.emplace_back();   // ninth live primary
    expect (SessionFile::save (excess, file).wasOk() && SessionFile::load (file, loaded).failed());
    auto& extra = excess.tracks.back();
    extra.channelId = live.front().id;
    extra.duplicateNumber = 2;      // 25th duplicate, with an available number for this mic
    expect (SessionFile::save (excess, file).wasOk() && SessionFile::load (file, loaded).failed());
    expect (Edit::deleteTrack (s, three) && ! Edit::duplicateTrack (s, live.front().id).isNull());
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).wasOk());
}

void StudioTests::duplicateMedia()
{
    beginTest ("two tracks sharing a take survive a move on first save, a copy on Save As and reopening each session");
    RecordingSession rig;
    auto& c = rig.control;
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto original = rig.clips().front();
    const auto primary = c.getSession().tracks.front().id;
    const auto dub = c.duplicateTrack (primary);
    const auto* copy = c.getSession().findTrack (dub);
    expect (copy && copy->clips.size() == 1 && copy->clips[0].file == original.file && copy->clips[0].id != original.id);
    if (! copy || copy->clips.size() != 1) return;
    const auto copyId = copy->clips.front().id;
    const auto first = rig.temp.path.getChildFile ("First/Voice.lmrec");
    const auto other = rig.temp.path.getChildFile ("Other/Voice.lmrec");
    const auto moved = first.getSiblingFile ("Audio Files").getChildFile (original.file.getFileName());
    const auto copied = other.getSiblingFile ("Audio Files").getChildFile (original.file.getFileName());
    expect (c.saveAs (first).wasOk() && ! original.file.exists() && moved.existsAsFile());
    expect (c.undo() && ! c.getSession().findTrack (dub) && rig.clips().front().file == moved);
    expect (c.redo() && c.getSession().findClip (copyId).second && c.getSession().findClip (copyId).second->file == moved);
    for (const auto& file : { first, other })
    {
        if (file == other) expect (c.saveAs (other).wasOk() && moved.hasIdenticalContentTo (copied));
        expect (c.open (file).wasOk());
        const auto expected = file == first ? moved : copied;
        expect (expected.getParentDirectory().getNumberOfChildFiles (juce::File::findFiles, "*.wav") == 1);
        for (const auto id : { original.id, copyId })
        {
            const auto [track, clip] = c.getSession().findClip (id);
            expect (track && track->id == (id == original.id ? primary : dub) && clip && clip->file == expected);
            if (! clip) return;
            std::vector<float> low, high;
            expect (dispatchUntil ([&] { return rig.mix.getStudio().getPeaks().get (clip->file, 0, 64, 1, 0, low, high); })
                    && low.front() == 0.25f && high.front() == 0.25f);
        }
    }
    beginTest ("export writes the shared region once per track under the two track names");
    ExportOptions options;
    options.folder = rig.temp.path;
    const auto exported = exportTracks (c.getSession(), options);
    expect (exported.result.wasOk() && exported.files.size() == 2);
    if (exported.files.size() == 2)
        expect (exported.files[0].getFileName() == "Vocal.wav" && exported.files[1].getFileName() == "Vocal 2.wav"
                && exported.files[0].hasIdenticalContentTo (exported.files[1]));
}

void StudioTests::deviceTracks()
{
    beginTest ("device inputs follow live mixer groups in creation order and keep separate mono and stereo numbers");
    Temp temp;
    Session s;
    ChannelInfo mic { {}, "Vocal", false }, room { {}, "Room", false };
    syncTracks (s, { mic, room });
    const auto channelDub = Edit::duplicateTrack (s, mic.id);
    syncTracks (s, { mic });
    const auto mono = Edit::addInputTrack (s, 2, false);
    const auto pair = Edit::addInputTrack (s, 2, true);
    const auto another = Edit::addInputTrack (s, 2, false);
    expect (s.tracks.size() == 6 && s.tracks[0].id == mic.id && s.tracks[1].id == channelDub && s.tracks[2].id == mono
            && s.tracks[3].id == pair && s.tracks[4].id == another && s.tracks[5].id == room.id);
    if (s.tracks.size() != 6) return;
    const auto monoName = trf ("입력 {0}", "3");
    expect (s.tracks[2].name == monoName && s.tracks[3].name == trf ("입력 {0}", "3-4") && s.tracks[4].name == monoName + " 2");
    expect (s.tracks[2].kind() == TrackKind::deviceInput && s.tracks[2].channelId.isNull() && ! s.tracks[2].hasChannel
            && ! s.tracks[2].recArm && s.tracks[2].clips.empty() && s.tracks[2].deviceInputFirst == 2 && s.tracks[3].stereo);
    expect (Edit::deleteTrack (s, another));
    const auto guide = wave (temp.path, "Input guide", 0.5f, 0, 1, 32);
    expect (Edit::placeTake (s, mono, guide));
    const auto dub = Edit::duplicateTrack (s, mono);
    const auto* copied = s.findTrack (dub);
    expect (copied && copied->kind() == TrackKind::deviceInput && copied->name == monoName + " 2" && copied->clips.size() == 1
            && copied->clips[0].file == guide.file && copied->clips[0].id != guide.id && valid (s));
    expect (syncTracks (s, { room }) && s.tracks[0].id == room.id && s.tracks[1].id == mono && s.tracks[2].id == pair
            && s.tracks[3].id == dub && s.tracks[4].id == mic.id && ! s.tracks[4].hasChannel && s.tracks[5].id == channelDub);
    expect (syncTracks (s, { mic }) && s.tracks[2].id == mono && s.tracks[5].id == room.id);
    expect (Edit::addInputTrack (s, -1, false).isNull() && Edit::addInputTrack (s, 63, true).isNull());
    const auto lastMono = Edit::addInputTrack (s, 63, false);
    const auto lastPair = Edit::addInputTrack (s, 62, true);
    const auto top = juce::uint64 (1) << 63;
    expect (! lastMono.isNull() && ! lastPair.isNull() && s.findTrack (lastMono)->hasRecordingInput (top)
            && ! s.findTrack (lastPair)->hasRecordingInput (top) && s.findTrack (lastPair)->hasRecordingInput (top | (top >> 1)));

    beginTest ("version 2 stores physical tracks and their regions in sessions and backups, rejecting mixed or invalid inputs");
    const auto file = temp.path.getChildFile ("Inputs.lmrec");
    expect (SessionFile::save (s, file).wasOk() && SessionFile::backup (s, file, juce::Time::getCurrentTime()).wasOk());
    auto files = file.getSiblingFile ("Session File Backups").findChildFiles (juce::File::findFiles, false, "*.lmrec");
    expectEquals (files.size(), 1);
    files.add (file);
    Session loaded;
    for (const auto& path : files)
    {
        expect (SessionFile::load (path, loaded).wasOk());
        const auto* input = loaded.findTrack (pair);
        const auto* clone = loaded.findTrack (dub);
        expect (input && input->kind() == TrackKind::deviceInput && input->stereo && input->deviceInputFirst == 2
                && clone && ! clone->stereo && clone->duplicateNumber == 2 && clone->clips.size() == 1
                && clone->clips[0].file == guide.file && loaded.findClip (guide.id).first == loaded.findTrack (mono));
    }
    const auto saved = juce::JSON::parse (file);
    const auto row = saved["tracks"][3];
    expect (saved["version"] == juce::var (2) && row["id"].toString() == pair.toString() && row["stereo"] == juce::var (true)
            && row["deviceInputFirst"] == juce::var (2) && ! row.hasProperty ("channelId") && ! row.hasProperty ("hasChannel"));
    const auto rejects = [&] (int index, const char* field, const juce::var& value)
    {
        auto bad = saved.clone();
        bad["tracks"][index].getDynamicObject()->setProperty (field, value);
        return file.replaceWithText (juce::JSON::toString (bad)) && SessionFile::load (file, loaded).failed();
    };
    expect (rejects (2, "deviceInputFirst", -1) && rejects (2, "deviceInputFirst", 64) && rejects (3, "deviceInputFirst", 63));
    expect (rejects (2, "deviceInputFirst", 2.5) && rejects (0, "deviceInputFirst", 0));
    expect (rejects (2, "channelId", mic.id.toString()) && rejects (3, "hasChannel", false) && rejects (4, "duplicateNumber", 0));

    beginTest ("device tracks and channel duplicates share 24 slots, including after saving and reopening");
    for (int added = static_cast<int> (s.tracks.size()) - 2; added < Session::maxAddedTracks; ++added)
        expect (! Edit::addInputTrack (s, 1, false).isNull());
    expect (! Edit::canAddTrack (s) && s.tracks.size() == Session::maxAddedTracks + 2 && Edit::addInputTrack (s, 2, true).isNull()
            && Edit::duplicateTrack (s, mic.id).isNull() && Edit::duplicateTrack (s, mono).isNull());
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).wasOk());
    auto extra = *s.findTrack (pair);
    extra.id = juce::Uuid(); extra.deviceInputFirst = 0;
    s.tracks.push_back (extra);
    expect (SessionFile::save (s, file).wasOk() && SessionFile::load (file, loaded).failed());
    expect (Edit::deleteTrack (loaded, channelDub) && ! Edit::addInputTrack (loaded, 0, true).isNull());
}

void StudioTests::deviceInputs()
{
    beginTest ("the input picker uses the channel-card labels and lists the mixer channels using either side");
    RecordingSession rig;
    auto& c = rig.control;
    const auto mic = rig.doc.getSession().channels.front().id;
    rig.doc.setChannelInput (mic, 2, true);
    const auto choices = c.getInputChoices();
    expect (choices.size() == 96);
    if (choices.size() != 96) return;
    const juce::StringArray vocal { "Vocal" }, names { "Analog L", "Analog R" };
    expect (! choices[2].stereo && choices[2].first == 2 && choices[2].label == "3" && choices[2].channelNames == vocal
            && choices[3].channelNames == vocal && choices[1].channelNames.isEmpty());
    expect (choices[65].stereo && choices[65].first == 2 && choices[65].label == "3-4" && choices[65].channelNames == vocal
            && choices.back().first == 62 && choices.back().label == "63-64");
    expect (deviceChannelLabel (1, false, names) == "2  Analog R" && deviceChannelLabel (0, true, names) == "1-2  Analog L");
    rig.doc.setChannelInput (mic, 0, false);
    c.windowOpened();
    c.setCollabSource (StudioEngine::CollabSource::raw);
    const auto& s = c.getSession();
    expect (c.canAddInputTrack());
    const auto mono = c.addInputTrack (2, false);
    const auto pair = c.addInputTrack (2, true);
    expect (! mono.isNull() && ! pair.isNull() && c.isDirty() && c.undo() && ! s.findTrack (pair) && s.findTrack (mono)
            && c.redo() && s.findTrack (pair) && s.findTrack (pair)->clips.empty());
    if (! s.findTrack (mono) || ! s.findTrack (pair)) return;
    c.toggleChannelOn (pair);
    expect (! c.isChannelOn (pair) && rig.doc.getSession().findChannel (mic)->on && rig.doc.getSession().channels.size() == 1);

    beginTest ("arming follows the active physical inputs, including both sides of a stereo pair at the same rate");
    rig.mix.prepare (48000, 64, juce::BigInteger (0x5));   // enabled physical inputs 1 and 3
    c.setRecArm (pair, true);
    c.setRecArm (mono, true);
    expect (s.findTrack (mono)->recArm && ! s.findTrack (pair)->recArm && ! c.hasRecordingInput (*s.findTrack (pair)));
    rig.mix.prepare (48000, 64, juce::BigInteger (0xd));   // enabled 1, 3, 4, packed in three callback buffers
    c.setRecArm (pair, true);
    c.setRecArm (mic, true);
    expect (c.hasRecordingInput (*s.findTrack (pair)) && s.findTrack (pair)->recArm && c.canDuplicateTrack (mono));

    beginTest ("mixer and standalone mono/stereo takes share frame zero of each block; unused live inputs do not reach any output");
    constexpr int frames = 480, start = 19;
    juce::AudioBuffer<float> input (3, frames), output (2, frames);
    input.clear();
    const auto render = [&] {
        rig.mix.renderBlock (input.getArrayOfReadPointers(), 3, output.getArrayOfWritePointers(), 2, frames);
    };
    rig.doc.setChannelOn (mic, false);
    render();   // finish the mic OFF ramp
    rig.mix.setObsEnabled (true);
    ObsRing obs (rig.ringName);
    collab::CollabTransport transport;
    rig.mix.getCollab().attach (transport);
    rig.mix.getCollab().setConnected (true);
    for (int i = 0; i < frames; ++i)
    {
        input.setSample (0, i, (i % 17 + 1) / 128.0f);
        input.setSample (1, i, (i % 47 + 1) / 128.0f);
        input.setSample (2, i, -(i % 53 + 1) / 128.0f);
    }
    c.setPlayhead (start);
    expect (c.record().isEmpty() && c.isRecording());
    expect (! c.canAddInputTrack() && c.addInputTrack (4, false).isNull() && ! c.canDeleteTrack (mono)
            && ! c.deleteTrack (mono) && ! c.canDuplicateTrack (pair) && c.duplicateTrack (pair).isNull());
    render();
    auto live = rig.mix.getStudio().takesInProgress();
    expect (live.size() == 3 && std::all_of (live.begin(), live.end(), [=] (const auto& take) {
        return take.second.position == start && take.second.length == frames;
    }));
    expect (output.getMagnitude (0, frames) == 0.0f && obs.silent());
    int packets = 0;
    rig.mix.getCollab().drain ([&] (const collab::Header& h, const uint8_t* data) {
        ++packets;
        expect (packetEquals (h, data, 0, 0));
    });
    expect (packets > 0 && c.readInputLevel (mono, 0) == input.getMagnitude (1, 0, frames)
            && c.readInputLevel (pair, 1) == input.getMagnitude (2, 0, frames));
    c.stop();
    for (const auto id : { mic, mono, pair })
    {
        const auto* t = s.findTrack (id);
        expect (t && t->clips.size() == 1);
        if (! t || t->clips.size() != 1) return;
        const auto& take = t->clips.front();
        auto r = readWave (take.file);
        expect (take.position == start && take.length == frames && take.name == t->name + "_01" && r
                && r->bitsPerSample == 24 && r->sampleRate == 48000 && r->lengthInSamples == frames && r->numChannels == (id == pair ? 2u : 1u));
        if (! r || r->lengthInSamples != frames) return;
        const auto pcm = decoded (*r);
        bool same = true;
        for (int ch = 0; ch < pcm.getNumChannels(); ++ch)
            for (int i = 0; i < frames; ++i)
                same &= pcm.getSample (ch, i) == input.getSample ((id == mic ? 0 : 1) + ch, i);
        expect (same, t->name);
    }

    beginTest ("recorded device tracks retain their takes through delete, undo, offline playback and export");
    const auto takeId = s.findTrack (pair)->clips[0].id;
    c.setSelection ({ start, start + frames, { pair } });
    expect (c.deleteTrack (pair) && c.getSelection().tracks.empty() && c.undo() && s.findClip (takeId).first == s.findTrack (pair));
    rig.mix.prepare (48000, 64, juce::BigInteger (1));
    expect (! s.findTrack (mono)->recArm && ! s.findTrack (pair)->recArm && ! c.hasRecordingInput (*s.findTrack (pair)));
    c.setRecArm (pair, true);
    expect (! s.findTrack (pair)->recArm && c.canDeleteTrack (pair));
    c.setSolo (pair, true);
    c.setPlayhead (start);
    c.togglePlay();
    rig.mix.renderBlock (nullptr, 0, output.getArrayOfWritePointers(), 2, frames);
    bool stereoPlays = true;
    for (int i = 0; i < frames; ++i)
        stereoPlays &= output.getSample (0, i) == input.getSample (1, i) && output.getSample (1, i) == input.getSample (2, i);
    expect (stereoPlays);
    c.stop();
    ExportOptions options;
    options.folder = rig.temp.path;
    const auto exported = exportTracks (s, options);
    expect (exported.result.wasOk() && exported.files.size() == 3
            && exported.folder.getChildFile (s.findTrack (pair)->name + ".wav").existsAsFile());
    rig.mix.prepare (48000, 64, juce::BigInteger (0xd));
    render();
    expect (! s.findTrack (pair)->recArm && c.readInputLevel (pair, 1) == input.getMagnitude (2, 0, frames));
    c.windowClosed();
    render();
    expect (c.readInputLevel (pair, 1) == 0.0f);
}

void StudioTests::reopenArmedInputs()
{
    beginTest ("armed device inputs survive a buffer change and only a missing input disarms on reopen");
    RecordingSession rig;
    auto& c = rig.control;
    const auto& s = c.getSession();
    const juce::BigInteger both (3);
    rig.mix.prepare (48000, 64, both);
    const auto one = c.addInputTrack (0, false), two = c.addInputTrack (1, false);
    expect (! one.isNull() && ! two.isNull());
    if (one.isNull() || two.isNull()) return;
    c.setRecArm (one, true);
    c.setRecArm (two, true);
    rig.mix.shutdown();
    expect (s.findTrack (one)->recArm && s.findTrack (two)->recArm && ! c.hasRecordingInput (*s.findTrack (two)));
    rig.mix.prepare (48000, 128, both);
    expect (s.findTrack (one)->recArm && s.findTrack (two)->recArm);
    expect (c.record().isEmpty());
    juce::AudioBuffer<float> input (2, 64), out (2, 64);
    input.clear();
    input.setSample (1, 0, 0.5f);
    rig.mix.renderBlock (input.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, 64);
    c.stop();
    expect (s.findTrack (one)->clips.size() == 1 && s.findTrack (two)->clips.size() == 1);

    rig.mix.shutdown();
    rig.mix.prepare (48000, 128, juce::BigInteger (1));
    expect (s.findTrack (one)->recArm && ! s.findTrack (two)->recArm);
}

void StudioTests::mixerStereoPairs()
{
    beginTest ("two mixer channels on stereo 2-3 offer one ordered input choice with both names");
    RecordingSession rig;
    auto& c = rig.control;
    const auto vocal = rig.doc.getSession().channels.front().id;
    const auto room = rig.doc.addChannel();
    rig.doc.renameChannel (room, "Room");
    rig.mix.prepare (48000, 64, juce::BigInteger (15));
    rig.doc.setChannelInput (vocal, 1, false);
    const auto standardCount = c.getInputChoices().size();
    rig.doc.setChannelInput (vocal, 1, true);
    rig.doc.setChannelInput (room, 1, true);
    const auto choices = c.getInputChoices();
    const auto isTwoThree = [] (const auto& item) { return item.stereo && item.first == 1; };
    expect (choices.size() == standardCount + 1 && std::count_if (choices.begin(), choices.end(), isTwoThree) == 1);
    const auto pair = std::find_if (choices.begin(), choices.end(), isTwoThree);
    if (pair != choices.end())
    {
        expect (pair != choices.begin() && (pair - 1)->stereo && (pair - 1)->first == 0
                && pair + 1 != choices.end() && (pair + 1)->stereo && (pair + 1)->first == 2);
        expect (pair->label == "2-3" && pair->channelNames == juce::StringArray { "Vocal", "Room" });
        const auto id = c.addInputTrack (pair->first, pair->stereo);
        const auto* t = c.getSession().findTrack (id);
        expect (t && t->kind() == TrackKind::deviceInput && t->deviceInputFirst == 1 && t->stereo && c.hasRecordingInput (*t));
    }
    rig.mix.prepare (48000, 64, juce::BigInteger (3));   // input 3 is absent
    const auto limited = c.getInputChoices();
    expect (std::none_of (limited.begin(), limited.end(), isTwoThree));
}

void StudioTests::duplicateOfflineTracks()
{
    beginTest ("a session opened on a smaller device can duplicate regions from device and mixer tracks");
    RecordingSession rig;
    auto& c = rig.control;
    auto recorded = c.getSession();
    const auto mic = recorded.tracks.front().id;
    rig.doc.setChannelInput (mic, 2, false);
    const auto input = Edit::addInputTrack (recorded, 2, false);
    expect (Edit::placeTake (recorded, mic, wave (rig.temp.path, "Mixer guide", 0.25f, 0, 1, 64))
            && Edit::placeTake (recorded, input, wave (rig.temp.path, "Input guide", 0.5f, 0, 1, 64)));
    const auto file = rig.temp.path.getChildFile ("Voices.lmrec");
    rig.mix.prepare (48000, 64, juce::BigInteger (3));
    expect (SessionFile::save (recorded, file).wasOk() && c.open (file).wasOk());
    const auto& s = c.getSession();
    for (const auto sourceId : { input, mic })
    {
        expect (c.canDuplicateTrack (sourceId));
        const auto copyId = c.duplicateTrack (sourceId);
        const auto* source = s.findTrack (sourceId);
        const auto* copy = s.findTrack (copyId);
        expect (source && copy && source->clips.size() == 1 && copy->clips.size() == 1
                && source->clips[0].file == copy->clips[0].file && source->clips[0].id != copy->clips[0].id);
        if (sourceId == input && source && copy)
        {
            c.setRecArm (sourceId, true);
            c.setRecArm (copyId, true);
            expect (! source->recArm && ! copy->recArm);
        }
    }
}

void StudioTests::engine()
{
    Temp temp;
    beginTest ("armed raw inputs share their first frame, ignore plugins and OFF, checkpoint while recording and preserve file numbers");
    {
        MixEngine mix (mapping());
        MixSession m; m.addChannel(); m.addChannel();
        m.channels[1].stereo = true; m.channels[1].on = false; m.channels[1].inputFirst = 0;
        mix.applySession (m); mix.prepare (48000, 257);
        mix.getChannelChain (m.channels[0].id)->addPlugin (std::make_unique<TestGainPlugin> (0.25f));
        mix.setMonitorMuted (true);
        Session s;
        syncTracks (s, { { m.channels[0].id, "Mic?", false }, { m.channels[1].id, "Mic?", true } });
        s.tracks[0].recArm = s.tracks[1].recArm = true;
        auto guide = wave (temp.path, "Guide", 0.125f, 0, 1, 52000);
        s.tracks.emplace_back().hasChannel = false; s.tracks.back().clips = { guide };
        s.tracks[0].clips = { guide }; s.tracks[0].clips[0].id = juce::Uuid();
        auto& studio = mix.getStudio();
        studio.setSession (s);
        const auto folder = temp.path.getChildFile ("Audio Files");
        folder.createDirectory();
        folder.getChildFile ("Mic__01.wav").replaceWithText ("occupied");
        juce::AudioBuffer<float> input (2, 48319), output (2, 48319);
        for (int i = 0; i < input.getNumSamples(); ++i)
        {
            input.setSample (0, i, 0.37f * std::sin (0.0063f * static_cast<float> (i)) + 0.1f);
            input.setSample (1, i, -0.125f + 0.05f * std::cos (0.001f * static_cast<float> (i)));
        }
        expect (studio.record (19, folder).isEmpty());
        mix.renderBlock (input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, input.getNumSamples());
        expectEquals (output.getSample (0, 5000), 0.125f); // only the unarmed guide plays during a take
        const auto live = studio.takesInProgress();
        expect (live.size() == 2 && studio.getPosition() == 19 + input.getNumSamples());
        if (live.size() != 2) return;
        expect (live[0].second.length == input.getNumSamples() && live[1].second.position == 19);
        expect (recording::checks::waitFor ([&]
        {
            auto source = readWave (live[0].second.file);
            return source && source->lengthInSamples >= 48000;
        }), "valid 24-bit WAV header before stop");
        const auto takes = studio.stop();
        expect (takes.size() == 2 && studio.getPosition() == 19 && ! studio.isRecording());
        if (takes.size() != 2) return;
        expect (takes[0].second.name == "Mic__02" && takes[1].second.name == "Mic__03");
        for (int t = 0; t < 2; ++t)
        {
            const auto& take = takes[static_cast<size_t> (t)];
            expect (take.first == s.tracks[static_cast<size_t> (t)].id && take.second.position == 19);
            auto reader = readWave (take.second.file);
            expect (reader && reader->bitsPerSample == 24 && reader->numChannels == static_cast<unsigned> (t + 1)
                    && reader->sampleRate == 48000 && reader->lengthInSamples == input.getNumSamples());
            if (! reader || reader->lengthInSamples != input.getNumSamples()) return;
            const auto samples = decoded (*reader);
            bool same = true;
            for (int ch = 0; ch < samples.getNumChannels(); ++ch)
                for (int i = 0; i < samples.getNumSamples(); ++i)
                    same &= std::abs (samples.getSample (ch, i) - input.getSample (ch, i)) <= 1.0f / 8388608;
            expect (same, "every raw PCM frame including first and last");
        }
    }

    std::vector<uint8_t> mainSend;
    for (const bool otherPair : { false, true })
    {
        // 녹음 모니터 (gom 2026-12-10 "같은 asio 장치 내에서 아웃풋을 다른걸 고르게 하라고"): 기본 = the master's pair 3-4
        // here; 1-2 of the same device takes only the regions, and the collab feed does not change by a sample
        beginTest (otherPair ? "녹음 모니터 on another pair of the same device: the regions play there alone, monitoring off; the collab feed is the same sample for sample"
                             : "playback reaches the remapped monitor pair and collab, bypassing monitor mute, OBS, simple recording and LUFS");
        Temp playbackFiles;
        const auto ringName = mapping();
        MixEngine mix (ringName);
        MixSession m; m.addChannel(); m.master.outputFirst = 2;
        mix.applySession (m); mix.setMonitorMuted (true); mix.prepare (48000, 120);
        if (otherPair) mix.setPlaybackOutput (0);
        expectEquals (mix.getPlaybackOutput(), otherPair ? 0 : -1);
        mix.setObsEnabled (true);
        ObsRing obs (ringName);
        collab::CollabTransport transport;
        mix.getCollab().attach (transport); mix.getCollab().setConnected (true);
        Session s; s.tracks.resize (2);
        s.tracks[0].clips = { wave (playbackFiles.path, "Vocal", 0.25f, 0, 1, 5200) };
        s.tracks[1].clips = { wave (playbackFiles.path, "Pair", 0.125f, -0.125f, 2, 5200) };
        auto& studio = mix.getStudio();
        studio.setSession (s); studio.setCollabSource (StudioEngine::CollabSource::plugin);
        const auto simple = playbackFiles.path.getChildFile ("simple"); simple.createDirectory();
        expect (mix.startRecording ({ recording::Format::wav, 320, simple.getFullPathName().toStdString() }));
        expect (recording::checks::waitFor ([&] { return mix.getRecorder().snapshot().state == recording::State::recording; }));
        expect (studio.play (0));
        juce::AudioBuffer<float> out (4, 120);
        bool routed = true, sent = true;
        std::vector<uint8_t> pcm;
        std::array<int, 2> packets {};
        const int playPair = otherPair ? 0 : 2, silentPair = otherPair ? 2 : 0;
        for (int block = 0; block < 40; ++block)
        {
            if (block == 20) studio.setCollabSource (StudioEngine::CollabSource::raw);
            mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 4, 120);
            routed &= out.getMagnitude (silentPair, 0, 120) == 0 && out.getMagnitude (silentPair + 1, 0, 120) == 0
                && out.getSample (playPair, 119) == 0.375f && out.getSample (playPair + 1, 119) == 0.125f;
            mix.getCollab().drain ([&] (const collab::Header& h, const uint8_t* payload)
            {
                ++packets[block < 20 ? 0 : 1];
                pcm.insert (pcm.end(), payload, payload + h.payloadBytes);
                sent &= packetEquals (h, payload, 0.375f, 0.125f);
            });
        }
        mix.getRecorder().finish();
        expect (routed);
        expect (sent && packets[0] > 0 && packets[1] > 0);
        if (otherPair) expect (pcm == mainSend);
        else mainSend = std::move (pcm);
        expect (obs.silent());
        mix.getLoudnessMeter().poll();
        expect (! mix.getLoudnessMeter().truePeakMax().valid);
        const auto files = simple.findChildFiles (juce::File::findFiles, true, "*.wav");
        expect (files.size() == 1);
        if (files.size() != 1) return;
        auto reader = readWave (files[0]);
        expect (reader && reader->lengthInSamples == 4800 && decoded (*reader).getMagnitude (0, 4800) == 0);
        // Windows audio (one stereo render endpoint): every pair is 1-2, so a chosen 1-2 or 3-4 plays where 기본 does
        (mix.*member (Split {})).store (true); (mix.*member (StereoOnly {})).store (true);
        s.tracks[1].solo = true; studio.setSession (s);
        mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 4, 120);
        const auto& stage = mix.*member (Stage {});
        expect (stage.getSample (0, 10) == 0.125f && stage.getSample (1, 10) == -0.125f);
        s.tracks[1].mute = true; studio.setSession (s);
        mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 4, 120);
        expect (stage.getMagnitude (0, 120) == 0);
        if (otherPair)
        {
            beginTest ("the live mic stays on the main pair while the regions play on 1-2; a pair the device lacks and 기본 play on the main pair");
            (mix.*member (Split {})).store (false); (mix.*member (StereoOnly {})).store (false);
            mix.setMonitorMuted (false);
            mix.getChannelChain (m.channels[0].id)->addPlugin (std::make_unique<TestGainPlugin> (0.5f));
            mix.getCollab().drain ([] (const collab::Header&, const uint8_t*) {}); // discard the solo/mute preview
            s.tracks[1].mute = false; studio.setSession (s);
            studio.stop(); expect (studio.play (0));
            std::array<float, 120> mic;
            mic.fill (0.5f);
            const float* inputs[] { mic.data() };
            studio.setCollabSource (StudioEngine::CollabSource::plugin);
            int mixedPackets = 0;
            for (int block = 0; block < 16; ++block)
            {
                if (block == 8) studio.setCollabSource (StudioEngine::CollabSource::raw);
                mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 4, 120);
                mix.getCollab().drain ([&] (const collab::Header& h, const uint8_t* payload)
                {
                    const float voice = block < 8 ? 0.25f : 0.5f;
                    expect (packetEquals (h, payload, voice + 0.125f, voice - 0.125f));
                    ++mixedPackets;
                });
            }
            expectEquals (mixedPackets, 16);
            expect (out.getSample (2, 119) == 0.25f && out.getSample (3, 119) == 0.25f);     // the mic, monitored
            expect (out.getSample (0, 119) == 0.125f && out.getSample (1, 119) == -0.125f);  // the regions alone
            mix.setPlaybackOutput (6);   // 7-8 on this four-output device: the main pair takes the regions
            mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 4, 120);
            expect (out.getMagnitude (0, 0, 120) == 0 && out.getMagnitude (1, 0, 120) == 0);
            expect (out.getSample (2, 119) == 0.375f && out.getSample (3, 119) == 0.125f);
            mix.setPlaybackOutput (-1);   // 기본
            mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 4, 120);
            expect (out.getMagnitude (0, 0, 120) == 0 && out.getSample (2, 119) == 0.375f && out.getSample (3, 119) == 0.125f);
            mix.setPlaybackOutput (2);    // 3-4 picked by name: the same as 기본 while the master is there
            mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 4, 120);
            expect (out.getMagnitude (0, 0, 120) == 0 && out.getSample (2, 119) == 0.375f && out.getSample (3, 119) == 0.125f);
            studio.stop();
            mix.setPlaybackOutput (0);
            mix.renderBlock (inputs, 1, out.getArrayOfWritePointers(), 4, 120);
            expect (out.getMagnitude (0, 0, 120) == 0 && out.getMagnitude (1, 0, 120) == 0, "stopped: nothing on 1-2");
        }
    }

    beginTest ("device-rate playback duration and interpolation; refusal includes both sample rates");
    {
        MixEngine mix (mapping());
        Session s; s.tracks.resize (1);
        auto take = wave (temp.path, "Resample", 0.25f, 0, 1, 240);
        take.fadeIn = 3;
        s.tracks[0].clips = { take };
        auto& studio = mix.getStudio();
        studio.setSession (s);
        expect (! studio.play (0));
        mix.prepare (96000, 67);
        const auto reason = studio.record (0, temp.path);
        expect (reason.contains ("48000") && reason.contains ("96000"));
        expect (studio.play (0));
        juce::AudioBuffer<float> out (2, 520);
        mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 520);
        expect (out.getSample (0, 0) == 0 && out.getSample (0, 1) == 0.0625f && out.getSample (0, 4) == 0.25f);
        expect (out.getSample (1, 479) > 0 && out.getMagnitude (480, 40) == 0 && studio.getPosition() == 260);
    }
    beginTest ("stopped device, no armed input and an unwritable audio folder refuse a take before capture");
    {
        MixEngine mix (mapping());
        MixSession mixer; mixer.addChannel ("Mic"); mix.applySession (mixer);
        auto& studio = mix.getStudio();
        Session s; syncTracks (s, { { mixer.channels[0].id, "Mic", false } });
        const auto path = temp.path.getChildFile ("refused");
        studio.setSession (s);
        expect (studio.record (0, path).isNotEmpty() && ! path.exists());
        mix.prepare (44100, 64); s.tracks[0].recArm = false;
        studio.setSession (s);
        expect (studio.record (0, path).isNotEmpty() && ! path.exists());
        s.tracks[0].recArm = true; studio.setSession (s);
        path.replaceWithText ("occupied");
        expect (studio.record (0, path).isNotEmpty() && path.loadFileAsString() == "occupied" && studio.stop().empty());
        expect (studio.record (0, temp.path.getChildFile ("first take")).isEmpty());
        juce::AudioBuffer<float> out (2, 64);
        mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64);
        expect (studio.stop().size() == 1);
        mix.prepare (48000, 64);
        const auto mismatch = studio.record (64, temp.path);
        expect (mismatch.contains ("44100") && mismatch.contains ("48000"));
    }
    beginTest ("raw collab centres mono, preserves stereo and follows the exact mic mute ramp before pan and output routing");
    {
        MixEngine mix (mapping());
        MixSession m; m.addChannel(); m.addChannel();
        m.channels[0].pan = 1; m.channels[1].stereo = true; m.channels[1].inputFirst = 1;
        m.channels[1].output = { false, true, 2 };
        mix.applySession (m); mix.prepare (48000, 120);
        collab::CollabTransport transport;
        mix.getCollab().attach (transport); mix.getCollab().setConnected (true);
        mix.getStudio().setCollabSource (StudioEngine::CollabSource::raw);
        juce::AudioBuffer<float> in (3, 120), out (4, 120);
        std::fill_n (in.getWritePointer (0), 120, 0.125f);
        std::fill_n (in.getWritePointer (1), 120, 0.25f);
        std::fill_n (in.getWritePointer (2), 120, -0.375f);
        std::array<float, 240> sent {};
        const auto render = [&]
        {
            mix.renderBlock (in.getArrayOfReadPointers(), 3, out.getArrayOfWritePointers(), 4, 120);
            mix.getCollab().drain ([&] (const collab::Header& h, const uint8_t* data)
            {
                collab::unpackPcm24 (data, sent.data(), h.frames);
            });
        };
        render();
        expectWithinAbsoluteError (sent[0], 0.375f, 1.0e-6f);
        expectWithinAbsoluteError (sent[1], -0.25f, 1.0e-6f);
        mix.setChannelMuted (m.channels[1].id, true);
        render();
        bool ramp = true;
        for (int i = 0; i < 120; ++i)
        {
            const float level = 1.0f - static_cast<float> (i) / 240.0f;
            ramp &= std::abs (sent[static_cast<size_t> (2 * i)] - (0.125f + 0.25f * level)) < 2.0e-6f
                 && std::abs (sent[static_cast<size_t> (2 * i + 1)] - (0.125f - 0.375f * level)) < 2.0e-6f;
        }
        expect (ramp);
        render(); render();
        expectWithinAbsoluteError (sent[239], 0.125f, 1.0e-6f);
    }
}

void StudioTests::overdub()
{
    beginTest ("duplicating a mic is one session edit; both headers switch the same mixer channel");
    RecordingSession rig;
    auto& c = rig.control;
    const auto& s = c.getSession();
    const auto mic = rig.doc.getSession().channels.front().id;
    const auto micName = juce::String::fromUTF8 ("메인 마이크");
    rig.doc.renameChannel (mic, micName);
    const auto folder = rig.temp.path.getChildFile ("Dubbing");
    expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
    const auto own = s.tracks.front().id;
    expect (c.canDuplicateTrack (own) && ! c.canDeleteTrack (own) && ! c.deleteTrack (own));
    const auto dub = c.duplicateTrack (own);
    expect (! dub.isNull() && c.isDirty() && rig.doc.getSession().channels.size() == 1);
    if (! s.findTrack (dub)) return;
    c.setSelection ({ 0, 0, { dub } });
    expect (c.undo() && ! c.isDirty() && ! c.canUndo() && c.getSelection().tracks.empty());
    expect (c.redo() && c.canDuplicateTrack (dub) && c.canDeleteTrack (dub) && s.findTrack (dub)->clips.empty());
    c.toggleChannelOn (dub);
    expect (! c.isChannelOn (own) && ! c.isChannelOn (dub) && ! rig.doc.getSession().findChannel (mic)->on);
    c.toggleChannelOn (own);
    expect (c.isChannelOn (own) && c.isChannelOn (dub) && rig.doc.getSession().findChannel (mic)->on);

    beginTest ("two armed rows of one mic produce separate PCM24 files with the same raw frames");
    c.setRecArm (own, true);
    c.setRecArm (dub, true);
    constexpr int frames = 64;
    rig.mix.setMonitorMuted (true);
    rig.mix.prepare (48000, frames);   // start with live monitoring fully muted to measure region playback
    juce::AudioBuffer<float> input (1, frames), out (2, frames);
    for (int i = 0; i < frames; ++i) input.setSample (0, i, (i + 1) / 256.0f);
    const auto render = [&] { rig.mix.renderBlock (input.getArrayOfReadPointers(), 1, out.getArrayOfWritePointers(), 2, frames); };
    expect (c.record().isEmpty() && c.isRecording());
    expect (! c.canDuplicateTrack (own) && ! c.canDeleteTrack (dub) && c.duplicateTrack (own).isNull() && ! c.deleteTrack (dub));
    render();
    auto live = rig.mix.getStudio().takesInProgress();
    expect (live.size() == 2 && live[0].first == own && live[1].first == dub
            && live[0].second.length == frames && live[1].second.length == frames);
    c.stop();
    expect (s.findTrack (own)->clips.size() == 1 && s.findTrack (dub)->clips.size() == 1);
    if (s.findTrack (own)->clips.empty() || s.findTrack (dub)->clips.empty()) return;
    const auto guide = s.findTrack (own)->clips.front(), firstDub = s.findTrack (dub)->clips.front();
    expect (guide.file.getFileName() == micName + "_01.wav" && firstDub.file.getFileName() == micName + " 2_01.wav");
    for (const auto& clip : { guide, firstDub })
    {
        auto wav = readWave (clip.file);
        expect (wav && wav->bitsPerSample == 24 && wav->sampleRate == 48000 && wav->numChannels == 1 && wav->lengthInSamples == frames);
        if (! wav || wav->lengthInSamples != frames) return;
        const auto raw = decoded (*wav);
        expect (std::equal (input.getReadPointer (0), input.getReadPointer (0) + frames, raw.getReadPointer (0)));
    }

    beginTest ("punching only the duplicate plays the original region and replaces only the duplicate's region");
    c.setPlayhead (0);
    c.setRecArm (own, false);
    expect (! s.findTrack (own)->recArm && s.findTrack (dub)->recArm && c.record().isEmpty());
    input.applyGain (-1.0f);
    render();
    live = rig.mix.getStudio().takesInProgress();
    expect (live.size() == 1 && live.front().first == dub && live.front().second.position == 0 && live.front().second.length == frames);
    for (int ch = 0; ch < 2; ++ch)
        expect (std::equal (input.getReadPointer (0), input.getReadPointer (0) + frames, out.getReadPointer (ch),
                            [] (float in, float played) { return played == -in; }));
    c.stop();
    expect (s.findTrack (own)->clips.front().id == guide.id && s.findTrack (dub)->clips.size() == 1 && ! s.findClip (firstDub.id).second);
    const auto finalDub = s.findTrack (dub)->clips.front();
    expect (finalDub.file.getFileName() == micName + " 2_02.wav" && finalDub.position == 0 && finalDub.length == frames);
    auto wav = readWave (finalDub.file);
    expect (wav && wav->lengthInSamples == frames);
    if (wav && wav->lengthInSamples == frames)
    {
        const auto raw = decoded (*wav);
        expect (std::equal (input.getReadPointer (0), input.getReadPointer (0) + frames, raw.getReadPointer (0)));
    }
    ExportOptions options; options.folder = rig.temp.path.getChildFile ("Export");
    const auto result = exportTracks (s, options);
    expect (result.result.wasOk() && result.files.size() == 2
            && result.files[0].getFileName() == micName + ".wav" && result.files[1].getFileName() == micName + " 2.wav");

    beginTest ("deleting a duplicate prunes the selection; one undo restores its identity, controls and recorded region");
    c.setTrackHeight (dub, 170);
    c.setSolo (dub, true);
    c.setMute (dub, true);
    expect (! s.findTrack (own)->solo && ! s.findTrack (own)->mute && s.findTrack (own)->height == Track::defaultHeight);
    c.setRecArm (own, true);
    expect (c.save().wasOk() && c.open (c.getFile()).wasOk() && ! s.findTrack (own)->recArm && ! s.findTrack (dub)->recArm);
    c.setSelection ({ 0, frames, { own, dub } });
    expect (c.deleteTrack (dub) && c.isDirty() && ! s.findTrack (dub) && c.getSelection().tracks == std::vector<juce::Uuid> { own });
    expect (c.undo() && ! c.canUndo() && ! c.isDirty() && s.findTrack (dub));
    const auto* restored = s.findTrack (dub);
    expect (restored && restored->clips.size() == 1 && restored->clips.front().id == finalDub.id && restored->clips.front().file == finalDub.file
            && restored->height == 170 && restored->solo && restored->mute);
    c.setSelection ({ 0, frames, { dub } });
    expect (c.redo() && ! s.findTrack (dub) && c.getSelection().tracks.empty());
}

void StudioTests::exports()
{
    Temp temp;
    beginTest ("one PCM24 file per nonempty track, trimmed extents, silent gaps, source fades and unique names");
    Session s; s.tracks.resize (3);
    auto a = wave (temp.path, "Mono", 0.5f, 0, 1, 20000);
    a.position = 12000; a.sourceStart = 400; a.length = 10000; a.fadeIn = 5; a.fadeOut = 3;
    auto tail = a; tail.id = juce::Uuid(); tail.position = 24000; tail.fadeIn = tail.fadeOut = 0;
    s.tracks[0].name = s.tracks[1].name = "Part";
    s.tracks[0].clips = { a, tail }; s.tracks[0].mute = true; s.tracks[0].stereo = true;
    auto b = wave (temp.path, "Stereo", -0.25f, 0.75f, 2, 18000);
    b.position = 300; s.tracks[1].clips = { b }; s.tracks[1].solo = true;
    ExportOptions options; options.folder = temp.path.getChildFile ("export");
    std::vector<double> progress;
    const auto result = exportTracks (s, options, [&] (double p) { progress.push_back (p); return true; });
    expect (result.result.wasOk() && result.files.size() == 2 && result.folder.getParentDirectory() == options.folder);
    if (result.files.size() != 2) return;
    expect (std::is_sorted (progress.begin(), progress.end()) && progress.front() == 0 && progress.back() == 1);
    expect (result.files[0].getFileName() == "Part.wav" && result.files[1].getFileName() == "Part (2).wav");
    auto mono = readWave (result.files[0]), stereo = readWave (result.files[1]);
    expect (mono && mono->lengthInSamples == 22000 && mono->numChannels == 1 && mono->bitsPerSample == 24);
    expect (stereo && stereo->lengthInSamples == 18000 && stereo->numChannels == 2 && stereo->bitsPerSample == 24);
    if (! mono || ! stereo) return;
    const auto data = decoded (*mono), sides = decoded (*stereo);
    expect (data.getSample (0, 0) == 0 && data.getSample (0, 2) == 0.25f && data.getSample (0, 4) == 0.5f);
    expect (data.getSample (0, 9998) == 0.25f && data.getSample (0, 9999) == 0 && data.getMagnitude (10000, 2000) == 0);
    expect (data.getSample (0, 12000) == 0.5f && data.getSample (0, 21999) == 0.5f);
    expect (sides.getSample (0, 100) == -0.25f);
    if (sides.getNumChannels() == 2) expectWithinAbsoluteError (sides.getSample (1, 100), 0.75f, 1.0f / 8388608);
    beginTest ("MP3 preserves the channel count of mono and stereo regions after changing the mic input");
    options.format = recording::Format::mp3;
    const auto mp3 = exportTracks (s, options);
    expect (mp3.result.wasOk() && mp3.files.size() == 2);
    if (mp3.files.size() == 2)
    {
        juce::MP3AudioFormat format;
        std::unique_ptr<juce::AudioFormatReader> reader (format.createReaderFor (mp3.files[0].createInputStream().release(), true));
        expect (reader && reader->numChannels == 1 && reader->lengthInSamples >= 22000);
        if (reader)
        {
            const auto pcm = decoded (*reader);
            expect (pcm.getMagnitude (0, pcm.getNumSamples()) > 0.1f);
        }
        reader.reset (format.createReaderFor (mp3.files[1].createInputStream().release(), true));
        expect (reader && reader->numChannels == 2);
        if (reader && reader->numChannels == 2)
        {
            const auto pcm = decoded (*reader);
            float difference = 0;
            for (int i = 0; i < pcm.getNumSamples(); ++i)
                difference = std::max (difference, std::abs (pcm.getSample (0, i) - pcm.getSample (1, i)));
            expect (difference > 0.1f);
        }
    }
    beginTest ("a 96 kHz mono take resamples to a one-channel MP3 at the encoder rate");
    Session highRate;
    highRate.sampleRate = 96000;
    highRate.tracks.emplace_back().clips = { wave (temp.path, "HighRate", 0.5f, 0, 1, 48000, 96000) };
    const auto resampled = exportTracks (highRate, options);
    expect (resampled.result.wasOk() && resampled.files.size() == 1);
    if (resampled.files.size() == 1)
    {
        juce::MP3AudioFormat format;
        std::unique_ptr<juce::AudioFormatReader> reader (format.createReaderFor (resampled.files[0].createInputStream().release(), true));
        expect (reader && reader->numChannels == 1 && reader->sampleRate == 48000
                && reader->lengthInSamples >= 24000 && reader->lengthInSamples < 27500);
        if (reader)
        {
            const auto pcm = decoded (*reader);
            expect (pcm.getMagnitude (0, pcm.getNumSamples()) > 0.1f);
        }
    }
    beginTest ("a mixed-width track preserves stereo and centres its mono region");
    auto mixed = s;
    a.position = b.end();
    mixed.tracks[1].clips.push_back (a);
    options.format = recording::Format::wav;
    const auto both = exportTracks (mixed, options);
    expect (both.result.wasOk() && both.files.size() == 2);
    if (both.files.size() == 2)
    {
        auto reader = readWave (both.files[1]);
        expect (reader && reader->numChannels == 2 && reader->lengthInSamples == 28000);
        if (reader && reader->numChannels == 2 && reader->lengthInSamples == 28000)
        {
            const auto pcm = decoded (*reader);
            expect (pcm.getSample (0, 100) == -0.25f);
            expectWithinAbsoluteError (pcm.getSample (1, 100), 0.75f, 1.0f / 8388608);
            expect (pcm.getSample (0, 18100) == 0.5f && pcm.getSample (1, 18100) == 0.5f);
            MixEngine monitor (mapping());
            monitor.prepare (mixed.sampleRate, 64);
            auto& playback = monitor.getStudio();
            playback.setSession (mixed);
            juce::AudioBuffer<float> out (2, 64);
            for (const int offset : { 100, 18100 })
            {
                expect (playback.play (b.position + offset));
                monitor.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64);
                for (int ch = 0; ch < 2; ++ch)
                    expectWithinAbsoluteError (pcm.getSample (ch, offset), out.getSample (ch, 0), 1.0f / 8388608);
                playback.stop();
            }
        }
    }
    beginTest ("cancelling or losing a source on a later track cleans only that export");
    options.format = recording::Format::wav;
    const auto cancel = exportTracks (s, options, [] (double p) { return p < 0.8; });
    expect (cancel.result.failed() && cancel.files.isEmpty() && ! cancel.folder.exists() && result.files[0].existsAsFile());
    s.tracks[1].clips[0].file = temp.path.getChildFile ("missing.wav");
    const auto missing = exportTracks (s, options);
    expect (missing.result.failed() && ! missing.folder.exists());
}

void StudioTests::soloBounce()
{
    beginTest ("solo mono tracks sum into one PCM24 file over their combined span, with fades and silent gaps");
    Temp temp;
    Session s;
    s.tracks.resize (4);
    auto& a = s.tracks[0];
    auto& b = s.tracks[2];
    a.name = "A";
    b.name = "B";
    a.solo = b.solo = true;
    a.stereo = true; // input width can change after recording
    auto first = wave (temp.path, "A take", 0.5f, 0, 1, 4000);
    first.position = 9000;
    first.fadeIn = first.fadeOut = 3;
    auto tail = first;
    tail.id = juce::Uuid();
    tail.position = 19000;
    tail.length = 3000;
    tail.fadeIn = tail.fadeOut = 0;
    a.clips = { first, tail };
    auto early = wave (temp.path, "B take", 0.25f, 0, 1, 10000);
    early.position = 1000;
    b.clips = { early };
    auto pair = wave (temp.path, "Pair", -0.25f, 0.625f, 2, 24000);
    s.tracks[1].clips = { pair };
    s.tracks[3].clips = { pair };
    s.tracks[3].clips.front().id = juce::Uuid();
    s.tracks[3].solo = s.tracks[3].mute = true;
    expect (canSoloBounce (s) && soloBounceTracks (s) == std::vector<const Track*> { &a, &b });

    ExportOptions options;
    options.folder = temp.path.getChildFile ("export");
    options.soloBounce = true;
    std::vector<double> progress;
    const auto mono = exportTracks (s, options, [&] (double p) { progress.push_back (p); return true; });
    expect (mono.result.wasOk() && mono.files.size() == 1 && mono.folder.getParentDirectory() == options.folder);
    expect (progress.size() >= 3 && progress.front() == 0 && progress.back() == 1
            && std::is_sorted (progress.begin(), progress.end()));
    if (mono.files.size() == 1)
    {
        expect (mono.files[0] == mono.folder.getChildFile ("A + B.wav") && mono.folder.getNumberOfChildFiles (juce::File::findFiles) == 1);
        auto reader = readWave (mono.files[0]);
        expect (reader && reader->numChannels == 1 && reader->bitsPerSample == 24 && reader->lengthInSamples == 21000);
        if (reader && reader->numChannels == 1 && reader->lengthInSamples == 21000)
        {
            const auto pcm = decoded (*reader);
            expect (pcm.getSample (0, 0) == 0.25f && pcm.getSample (0, 8000) == 0.25f);
            expect (pcm.getSample (0, 8001) == 0.5f && pcm.getSample (0, 8002) == 0.75f && pcm.getSample (0, 9999) == 0.75f);
            expect (pcm.getSample (0, 10000) == 0.5f && pcm.getSample (0, 11998) == 0.25f && pcm.getSample (0, 11999) == 0);
            expect (pcm.getMagnitude (12000, 6000) == 0 && pcm.getSample (0, 18000) == 0.5f && pcm.getSample (0, 20999) == 0.5f);
        }
    }

    beginTest ("a stereo region keeps both sides, adds mono equally and saturates peaks at PCM24 full scale");
    pair.id = early.id;
    pair.position = early.position;
    pair.length = early.length;
    b.clips = { pair };
    const auto stereo = exportTracks (s, options);
    expect (stereo.result.wasOk() && stereo.files.size() == 1);
    if (stereo.files.size() == 1)
    {
        auto reader = readWave (stereo.files[0]);
        expect (reader && reader->numChannels == 2 && reader->bitsPerSample == 24 && reader->lengthInSamples == 21000);
        if (reader && reader->numChannels == 2 && reader->lengthInSamples == 21000)
        {
            const auto pcm = decoded (*reader);
            constexpr float step = 1.0f / 8388608;
            expectWithinAbsoluteError (pcm.getSample (0, 8001), 0.0f, step);
            expectWithinAbsoluteError (pcm.getSample (1, 8001), 0.875f, step);
            expect (pcm.getSample (0, 8002) == 0.25f && pcm.getSample (1, 8002) == 1.0f - step);
            expect (pcm.getSample (0, 18000) == 0.5f && pcm.getSample (1, 18000) == 0.5f);
        }
    }

    beginTest ("MP3 writes one stereo file at the selected bitrate");
    options.format = recording::Format::mp3;
    options.mp3Kbps = 128;
    const auto mp3 = exportTracks (s, options);
    expect (mp3.result.wasOk() && mp3.files.size() == 1);
    if (mp3.files.size() == 1)
    {
        expect (mp3.files[0] == mp3.folder.getChildFile ("A + B.mp3") && mp3.folder.getNumberOfChildFiles (juce::File::findFiles) == 1);
        recording::checks::Result check;
        const auto encoded = recording::checks::mp3 (check, mp3.files[0], 48000, 128);
        expect (encoded.mpegFrames >= 21000 && encoded.audio.getMagnitude (0, encoded.audio.getNumSamples()) > 0.1f);
    }

    beginTest ("joined track names are sanitised and limited to 100 characters");
    options.format = recording::Format::wav;
    a.name = "  A/B";
    b.name = juce::String::repeatedString ("b", 110);
    const auto named = exportTracks (s, options);
    expect (named.result.wasOk() && named.files.size() == 1
            && named.files[0].getFileName() == "A_B + " + juce::String::repeatedString ("b", 94) + ".wav");

    beginTest ("cancellation and a missing source remove the partial bounce and its folder");
    const auto completed = options.folder.getNumberOfChildFiles (juce::File::findFilesAndDirectories);
    double stoppedAt = 0;
    const auto cancelled = exportTracks (s, options, [&] (double p) { stoppedAt = p; return p == 0; });
    expect (stoppedAt > 0 && stoppedAt < 1 && cancelled.result.failed() && cancelled.files.isEmpty() && ! cancelled.folder.exists());
    const auto missing = temp.path.getChildFile ("missing.wav");
    a.clips.back().file = missing;
    const auto failed = exportTracks (s, options);
    expect (failed.result.failed() && failed.result.getErrorMessage().contains (missing.getFullPathName())
            && failed.files.isEmpty() && ! failed.folder.exists());
    expectEquals (options.folder.getNumberOfChildFiles (juce::File::findFilesAndDirectories), completed);

    beginTest ("no solo, an empty solo and a muted solo report the existing no-regions error");
    options.folder = temp.path.getChildFile ("no-solo");
    expect (options.folder.createDirectory().wasOk());
    for (auto& track : s.tracks) track.solo = false;
    const auto expectNoBounce = [&]
    {
        expect (! canSoloBounce (s) && soloBounceTracks (s).empty());
        const auto empty = exportTracks (s, options);
        expect (empty.result.failed() && empty.result.getErrorMessage() == tr ("내보낼 오디오 리전이 없습니다.")
                && empty.files.isEmpty() && options.folder.getNumberOfChildFiles (juce::File::findFilesAndDirectories) == 0);
    };
    expectNoBounce();
    a.clips.clear();
    a.solo = true;
    expectNoBounce();
    b.solo = b.mute = true;
    expectNoBounce();

    beginTest ("the controller follows solo and mute changes and remembers a successful bounce destination");
    RecordingSession rig;
    auto& control = rig.control;
    rig.arm();
    const auto id = control.getSession().tracks.front().id;
    control.setSolo (id, true);
    expect (! control.canSoloBounce());
    expect (rig.take() && control.canSoloBounce());
    control.setMute (id, true);
    expect (! control.canSoloBounce());
    control.setMute (id, false);
    control.setSolo (id, false);
    expect (! control.canSoloBounce());
    control.setSolo (id, true);
    expect (control.canSoloBounce() && ! control.duplicateTrack (id).isNull());
    options.folder = rig.temp.path.getChildFile ("deliver");
    bool bounced = false;
    control.exportAsync (options, {}, [&] (const ExportResult& result)
    {
        bounced = result.result.wasOk() && result.files.size() == 1 && result.files[0].getFileName() == "Vocal.wav";
    });
    expect (dispatchUntil ([&] { return ! control.isExporting(); }) && bounced && control.getExportFolder() == options.folder);
}

void StudioTests::controller()
{
    Temp temp;
    LiveMixSettings settings (temp.path.getChildFile ("settings"));
    const auto folder = temp.path.getChildFile ("recordings");
    settings.setRecordingOptions ({ recording::Format::wav, 320, folder.getFullPathName().toStdString() });
    MixEngine mix (mapping());
    MixDocument doc (mix); doc.applyToEngine();
    StudioController control (mix.getStudio(), doc, settings);
    doc.addChannel(); // a mixer edit before starting through the recording hotkey, with the window closed
    const auto id = doc.getSession().channels.front().id;
    control.setRecArm (id, true);   // all ● start off (gom 2026-12-10): the first mic only; the added channel stays off
    beginTest ("first take establishes the device rate, every stop advances to its end and one undo removes the take");
    mix.prepare (44100, 120);
    const auto working = control.getWorkingFolder();
    expect (working.getParentDirectory() == folder && ! working.exists() && ! control.isDirty());
    juce::AudioBuffer<float> out (2, 120);
    std::array<float, 120> mic; mic.fill (0.25f); const float* in[] { mic.data() };
    const auto render = [&] { mix.renderBlock (in, 1, out.getArrayOfWritePointers(), 2, 120); };
    control.setPlayhead (31);
    expect (control.record().isEmpty() && control.isRecording());
    render(); control.togglePlay();
    expect (! control.isRecording() && control.getPlayhead() == 151 && control.isDirty());
    expect (control.getSession().sampleRate == 44100 && control.getSession().tracks[0].clips.size() == 1
            && control.getSession().tracks.size() == 2 && control.getSession().tracks[1].clips.empty() && ! control.getSession().tracks[1].recArm);
    expect (control.record().isEmpty()); render(); render(); control.stop();
    expect (control.getPlayhead() == 391 && control.getSession().tracks[0].clips.size() == 2);
    expect (control.undo() && control.getSession().tracks[0].clips.size() == 1 && control.getPlayhead() == 151);
    expect (control.getSession().tracks[1].clips.empty());
    expect (control.redo() && control.getPlayhead() == 391);
    beginTest ("Space returns playback to the insertion point; saving as a new folder keeps the session portable");
    control.setPlayhead (37); control.togglePlay(); render();
    expect (control.getPlayhead() == 157); control.stop();
    expect (control.getPlayhead() == 37);
    const auto file = temp.path.getChildFile ("saved/Vocal.lmrec");
    expect (control.saveAs (file).wasOk() && ! control.isDirty() && control.hasFile());
    expect (control.getSession().tracks[0].clips[0].file.isAChildOf (file.getParentDirectory().getChildFile ("Audio Files")));
    control.newSession(); expect (! control.hasFile() && ! control.isDirty());
    expect (control.open (file).wasOk() && control.getPlayhead() == 37 && ! control.isDirty() && ! control.canUndo());
    if (control.getSession().tracks[0].clips.size() != 2) return;
    const auto first = control.getSession().tracks[0].clips.front().id;
    beginTest ("drag previews overwrite only at the final drop; returning to mouse-down creates no history step");
    control.beginGesture(); control.moveClip (first, 160); control.moveClip (first, 31); control.endGesture();
    expect (! control.canUndo() && ! control.isDirty() && control.getSession().tracks[0].clips.size() == 2);
    control.beginGesture(); control.moveClip (first, 160); control.moveClip (first, 500); control.endGesture();
    expect (control.canUndo() && control.getSession().tracks[0].clips.size() == 2);
    expect (control.undo() && ! control.canUndo() && ! control.isDirty());
    expect (control.redo() && control.getSession().findClip (first).second->position == 500 && control.isDirty());
    expect (control.save().wasOk() && ! control.isDirty());
    beginTest ("device reopen interrupts on the message thread and places all written frames");
    control.setPlayhead (700);
    bool interrupted = false;
    control.onMessage = [&] (const juce::String& reason)
    {
        interrupted = reason.isNotEmpty() && juce::MessageManager::getInstance()->isThisTheMessageThread();
    };
    expect (! control.getSession().tracks[0].recArm);   // opening a session puts every ● off
    control.setRecArm (id, true);
    expect (control.record().isEmpty()); render(); render();
    mix.prepare (48000, 120);
    expect (dispatchUntil ([&] { return interrupted; }) && ! control.isRecording() && control.getPlayhead() == 940);
    expect (control.getSession().tracks[0].clips.back().file.getParentDirectory() == file.getParentDirectory().getChildFile ("Audio Files"));
    expect (control.record().contains ("44100"));
    beginTest ("raw/plugin feed follows window lifetime, raw honours the switch and mutes, I notifies the channel card");
    doc.setChannelOn (doc.getSession().channels[1].id, false);
    mix.getChannelChain (id)->addPlugin (std::make_unique<TestGainPlugin> (0.5f));
    collab::CollabTransport transport;
    mix.getCollab().attach (transport); mix.getCollab().setConnected (true);
    const auto sent = [&]
    {
        float last = -10;
        for (int i = 0; i < 5; ++i) render();
        mix.getCollab().drain ([&] (const collab::Header& h, const uint8_t* payload)
        {
            std::array<float, collab::framesPerPacket * 2> pair;
            collab::unpackPcm24 (payload, pair.data(), h.frames);
            last = pair[(h.frames - 1u) * 2];
        });
        return last;
    };
    control.setCollabSource (StudioEngine::CollabSource::raw);
    expectWithinAbsoluteError (sent(), 0.125f, 1.0e-6f);
    const auto closedOutput = out.getSample (0, 119);
    control.windowOpened();
    expectWithinAbsoluteError (sent(), 0.25f, 1.0e-6f);
    expectEquals (control.readInputLevel (id, 0), 0.25f);
    expectEquals (control.readInputLevel (id, 0), 0.0f);
    expectEquals (control.readInputLevel (id, 1), 0.25f);
    int changes = 0; doc.onValueChanged = [&] { ++changes; };
    control.toggleChannelOn (id);
    expect (changes > 0 && ! control.isChannelOn (id) && sent() == 0.0f);
    control.toggleChannelOn (id);
    mix.setChannelMuted (id, true); expectEquals (sent(), 0.0f);
    mix.setChannelMuted (id, false); mix.setAllChannelsMuted (true); expectEquals (sent(), 0.0f);
    mix.setAllChannelsMuted (false);
    control.setCollabSource (StudioEngine::CollabSource::plugin);
    expectWithinAbsoluteError (sent(), 0.125f, 1.0e-6f);
    control.setCollabSource (StudioEngine::CollabSource::raw);
    control.windowClosed();
    expectWithinAbsoluteError (sent(), 0.125f, 1.0e-6f);
    expectEquals (out.getSample (0, 119), closedOutput);
    beginTest ("export callbacks run on the message thread; 저장 위치 starts at the session's folder, keeps this session's export and resets with the next");
    ExportOptions options; options.folder = temp.path.getChildFile ("deliver");
    expect (control.getExportFolder() == file.getParentDirectory());
    bool exported = false, correctThread = true;
    double progress = -1;
    control.exportAsync (options, [&] (double p)
    {
        correctThread &= juce::MessageManager::getInstance()->isThisTheMessageThread() && p >= progress;
        progress = p;
    }, [&] (const ExportResult& result)
    {
        correctThread &= juce::MessageManager::getInstance()->isThisTheMessageThread();
        exported = result.result.wasOk();
    });
    expect (dispatchUntil ([&] { return ! control.isExporting(); }) && exported && correctThread && progress == 1);
    expect (control.getExportFolder() == options.folder);
    expect (control.open (file).wasOk() && control.getExportFolder() == file.getParentDirectory());
    {
        // the export window: its result is this session's; the session opened again (or another) starts clean, an
        // export still running then included (review 2026-12-10)
        StudioExportPanel panel (control, settings, {});
        auto* go = dynamic_cast<juce::Button*> (panel.findChildWithID ("export-start"));
        auto* result = panel.findChildWithID ("export-open-folder");
        expect (go != nullptr && result != nullptr);
        if (go != nullptr && result != nullptr)
        {
            go->onClick();
            expect (dispatchUntil ([&] { return ! control.isExporting(); }) && result->isVisible());
            expect (control.open (file).wasOk());
            panel.refresh();
            expect (! result->isVisible() && control.getExportFolder() == file.getParentDirectory());
            go->onClick();
            expect (control.isExporting() && control.open (file).wasOk());
            expect (dispatchUntil ([&] { return ! control.isExporting(); }));
            panel.refresh();
            expect (! result->isVisible());
        }
    }
    {
        // 솔로 채널 바운싱 beside 내보내기 (gom 2026-12-11 "A로가자"): the same row in halves, off until a soloed and
        // unmuted track has regions, then one file of the soloed tracks in a new dated folder of the 저장 위치
        StudioExportPanel panel (control, settings, {});
        auto* go = dynamic_cast<juce::Button*> (panel.findChildWithID ("export-start"));
        auto* bounce = dynamic_cast<juce::Button*> (panel.findChildWithID ("export-solo-bounce"));
        auto* result = panel.findChildWithID ("export-open-folder");
        expect (go != nullptr && bounce != nullptr && result != nullptr && ! control.getSession().tracks.empty());
        if (go != nullptr && bounce != nullptr && result != nullptr && ! control.getSession().tracks.empty())
        {
            const auto soloed = control.getSession().tracks.front().id;
            expect (go->isEnabled() && ! bounce->isEnabled() && ! control.canSoloBounce());
            expect (go->getY() == bounce->getY() && go->getHeight() == bounce->getHeight() && go->getRight() < bounce->getX()
                    && std::abs (go->getWidth() - bounce->getWidth()) <= 1 && bounce->getRight() == panel.getWidth() - 16);
            control.setSolo (soloed, true);
            control.setMute (soloed, true);   // soloed and muted: not heard, so not bounced
            panel.refresh();
            expect (! bounce->isEnabled());
            control.setMute (soloed, false);
            panel.refresh();
            expect (bounce->isEnabled() && go->isEnabled());
            const auto into = control.getExportFolder();
            const auto before = into.findChildFiles (juce::File::findDirectories, false);
            bounce->onClick();
            expect (control.isExporting() && ! go->isEnabled() && ! bounce->isEnabled());
            expect (dispatchUntil ([&] { return ! control.isExporting(); }) && result->isVisible());
            panel.refresh();
            expect (go->isEnabled() && bounce->isEnabled());
            auto made = into.findChildFiles (juce::File::findDirectories, false);
            for (const auto& old : before)
                made.removeFirstMatchingValue (old);
            expect (made.size() == 1);
            if (made.size() == 1)
            {
                const auto files = made[0].findChildFiles (juce::File::findFiles, false);
                expect (files.size() == 1 && files[0].hasFileExtension (".wav"));
            }
            control.setSolo (soloed, false);
            panel.refresh();
            expect (! bounce->isEnabled());
        }
    }
    control.newSession();
    expect (control.getExportFolder() == folder);   // never saved and no take: the 간단 레코딩 저장 위치
    settings.saveIfNeeded();
    LiveMixSettings again (temp.path.getChildFile ("settings"));
    expect (again.getStudioCollabRaw());
}

void StudioTests::takeNumbers()
{
    beginTest ("take names advance to 100 and 101 and reuse the first free number");
    RecordingSession rig;
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto folder = rig.clips().front().file.getParentDirectory();
    expect (rig.clips().front().name == "Vocal_01");
    bool filled = true;
    for (int number = 2; number <= 99; ++number)
        filled &= folder.getChildFile ("Vocal_" + juce::String (number).paddedLeft ('0', 2) + ".wav").create().wasOk();
    expect (filled && rig.take() && rig.take() && rig.clips().size() == 3);
    if (rig.clips().size() != 3) return;
    for (size_t i = 1; i <= 2; ++i)
    {
        const auto& clip = rig.clips()[i];
        const auto expectedName = i == 1 ? "Vocal_100" : "Vocal_101";
        auto reader = readWave (clip.file);
        expect (clip.name == expectedName && clip.file == folder.getChildFile (clip.name + ".wav")
                && reader && reader->lengthInSamples == 64);
    }
    expect (folder.getChildFile ("Vocal_08.wav").deleteFile() && rig.take() && rig.clips().back().name == "Vocal_08");
    expect (folder.getChildFile ("Vocal_99.wav").getSize() == 0);

    beginTest ("missing takes in undo or redo keep their file names when recording again");
    for (const bool redo : { false, true })
    {
        RecordingSession session;
        auto& control = session.control;
        expect (session.take() && session.clips().size() == 1);
        if (session.clips().empty()) return;
        const auto missing = session.clips().front().file;
        expect (missing.deleteFile());
        control.setSelection ({ 0, 64, { control.getSession().tracks.front().id } });
        expect ((redo ? control.undo() : control.remove()) && session.clips().empty());
        expect (session.take() && ! missing.exists() && session.clips().size() == 1
                && session.clips().front().name == "Vocal_02");
    }

    beginTest ("importing another file with the name of a missing clipboard take leaves the pasted region silent");
    RecordingSession session;
    auto& control = session.control;
    expect (control.saveAs (session.temp.path.getChildFile ("Show/Show.lmrec")).wasOk() && session.take());
    if (session.clips().empty()) return;
    const auto missing = session.clips().front().file;
    const auto track = control.getSession().tracks.front().id;
    control.setSelection ({ 0, 64, { track } });
    expect (control.copy() && control.undo() && missing.deleteFile());
    control.setMute (track, true);   // clear redo, leaving only the clipboard
    const auto source = wave (session.temp.path, "Vocal_01", 0.5f, 0, 1, 64);
    control.importAudio ({ source.file });
    expect (dispatchUntil ([&] { return ! control.isImporting(); }) && session.clips().size() == 1);
    if (session.clips().empty()) return;
    expect (session.clips().front().file.existsAsFile() && session.clips().front().file != missing);
    control.setSelection ({ 64, 64, { track } });
    expect (control.paste() && session.clips().back().file == missing && ! missing.exists());
}

void StudioTests::firstSave()
{
    beginTest ("first save moves shared take files and remaps undo, redo and clipboard");
    RecordingSession rig;
    auto& control = rig.control;
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto original = rig.clips().front().file;
    const auto fileId = original.getFileIdentifier();
    const auto working = control.getWorkingFolder();
    expect (control.getExportFolder() == working);   // a session not saved yet exports beside its takes
    const auto track = control.getSession().tracks.front().id;
    control.setSelection ({ 24, 24, { track } });
    expect (control.split() && control.setFades (rig.clips().front().id, 6, 0) && control.undo());
    control.setSelection ({ 4, 12, { track } });
    expect (control.copy() && control.canUndo() && control.canRedo());

    const auto file = rig.temp.path.getChildFile ("saved/Vocal.lmrec");
    const auto folder = file.getSiblingFile ("Audio Files");
    const auto occupied = folder.getChildFile (original.getFileName());
    expect (folder.createDirectory().wasOk() && occupied.replaceWithText ("existing"));
    const auto result = control.saveAs (file);
    expect (result.wasOk() && rig.clips().size() == 2, result.getErrorMessage());
    if (result.failed() || rig.clips().size() != 2) return;
    const auto moved = rig.clips().front().file;
    expect (moved.getParentDirectory() == folder && moved != occupied && occupied.loadFileAsString() == "existing");
    expect (fileId != 0 && moved.getFileIdentifier() == fileId && rig.clips().back().file == moved);
    expect (! original.exists() && ! working.exists() && control.getFile() == file && ! control.isDirty());
    Session stored;
    expect (SessionFile::load (file, stored).wasOk() && stored.tracks.size() == 1 && stored.tracks.front().clips.size() == 2
            && stored.tracks.front().clips.back().file == moved);
    expect (control.undo() && rig.clips().size() == 1 && rig.clips().front().file == moved);
    expect (control.redo() && rig.clips().size() == 2 && rig.clips().back().file == moved);
    expect (control.redo() && rig.clips().front().fadeIn == 6 && rig.clips().front().file == moved);
    control.setSelection ({ 80, 80, { track } });
    expect (control.paste() && rig.clips().back().file == moved && rig.clips().back().sourceStart == 4
            && rig.clips().back().length == 8);

    beginTest ("redo and clipboard takes travel with a first save, Save As and the next save in place");
    control.newSession();
    expect (rig.take() && rig.take() && rig.clips().size() == 2);
    if (rig.clips().size() != 2) return;
    const auto current = rig.clips().front().file;
    const auto redoOnly = rig.clips().back().file;
    control.setSelection ({ 64, 128, { track } });
    expect (control.copy());
    const auto firstSave = rig.temp.path.getChildFile ("retained/Vocal.lmrec");
    const auto firstAudio = firstSave.getSiblingFile ("Audio Files").getChildFile (redoOnly.getFileName());
    expect (control.undo() && control.saveAs (firstSave).wasOk());
    expect (! current.exists() && ! redoOnly.exists() && firstAudio.existsAsFile());
    const auto otherSave = rig.temp.path.getChildFile ("portable/Vocal.lmrec");
    const auto otherAudio = otherSave.getSiblingFile ("Audio Files").getChildFile (redoOnly.getFileName());
    expect (control.saveAs (otherSave).wasOk() && firstAudio.hasIdenticalContentTo (otherAudio));
    expect (control.redo() && rig.clips().size() == 2 && rig.clips().back().file == otherAudio);
    control.setSelection ({ 192, 192, { track } });
    expect (control.paste() && rig.clips().back().file == otherAudio && control.save().wasOk());
    expect (control.open (otherSave).wasOk() && rig.clips().size() == 3 && rig.clips().back().file == otherAudio);
    if (rig.clips().size() == 3) expect (readWave (rig.clips().back().file) != nullptr);

    beginTest ("a take held only by the clipboard survives clearing the redo history");
    control.newSession();
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto only = rig.clips().front().file;
    control.setSelection ({ 0, 64, { track } });
    expect (control.copy() && control.undo() && rig.clips().empty());
    control.setMute (track, true); // clears redo, leaving the clipboard as the only reference
    const auto boardSave = rig.temp.path.getChildFile ("board/Vocal.lmrec");
    expect (! control.canRedo() && control.saveAs (boardSave).wasOk());
    const auto boardAudio = boardSave.getSiblingFile ("Audio Files").getChildFile (only.getFileName());
    expect (! only.exists() && boardAudio.existsAsFile());
    expect (control.paste() && rig.clips().back().file == boardAudio && control.save().wasOk());

    beginTest ("saving an older session in place includes its restored work-folder WAV and preserves an external reference");
    control.newSession();
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    auto legacy = control.getSession();
    const auto workTake = rig.clips().front().file;
    auto guide = wave (rig.temp.path, "External", 0.5f, 0, 1, 64);
    guide.position = 64;
    legacy.tracks.front().clips.push_back (guide);
    const auto legacyFile = rig.temp.path.getChildFile ("old/Session.lmrec");
    expect (SessionFile::save (legacy, legacyFile).wasOk() && control.open (legacyFile).wasOk() && control.save().wasOk());
    const auto recovered = legacyFile.getSiblingFile ("Audio Files").getChildFile (workTake.getFileName());
    expect (workTake.hasIdenticalContentTo (recovered) && control.open (legacyFile).wasOk() && rig.clips().size() == 2
            && rig.clips().front().file == recovered && rig.clips().back().file == guide.file);
}

void StudioTests::saveRollback()
{
    beginTest ("a locked second take or a failed session write restores the original files");
    RecordingSession rig;
    auto& control = rig.control;
    expect (rig.take() && rig.take() && rig.clips().size() == 2);
    if (rig.clips().size() != 2) return;
    const auto first = rig.clips().front().file, second = rig.clips().back().file;
    const auto firstId = first.getFileIdentifier(), secondId = second.getFileIdentifier();
    const auto file = rig.temp.path.getChildFile ("saved/Vocal.lmrec");
    expect (SessionFile::save ({}, file).wasOk());
    const auto priorJson = file.loadFileAsString();
    const auto expectRestored = [&]
    {
        expect (firstId != 0 && secondId != 0 && first.getFileIdentifier() == firstId && second.getFileIdentifier() == secondId);
        expect (rig.clips().size() == 2 && rig.clips().front().file == first && rig.clips().back().file == second);
        expect (! control.hasFile() && control.isDirty() && control.canUndo() && control.getPlayhead() == 128);
        expect (file.loadFileAsString() == priorJson && ! file.getSiblingFile ("Audio Files").exists());
    };
    for (const auto& lockedFile : { second, file })
    {
        // Windows output streams deny renames until closed. Both failures follow the first successful move.
        auto lock = lockedFile.createOutputStream();
        expect (lock != nullptr);
        if (! lock) return;
        const auto result = control.saveAs (file);
        expect (result.failed() && result.getErrorMessage().contains (lockedFile.getFullPathName()));
        lock.reset();
        expectRestored();
    }
    control.setSelection ({ 64, 128, { control.getSession().tracks.front().id } });
    expect (control.remove() && rig.clips().size() == 1);
    {
        auto locked = second.createOutputStream(); // now only undo refers to this take
        expect (locked && control.saveAs (file).failed());
    }
    expect (first.getFileIdentifier() == firstId && second.getFileIdentifier() == secondId
            && file.loadFileAsString() == priorJson && ! file.getSiblingFile ("Audio Files").exists());
    expect (control.undo() && rig.clips().size() == 2 && rig.clips().back().file == second);
    expect (control.saveAs (file).wasOk() && ! first.exists() && ! second.exists() && file.loadFileAsString() != priorJson);
}

void StudioTests::savedCopy()
{
    beginTest ("saving in place keeps the take and a saved session's Save As copies it");
    RecordingSession rig;
    auto& control = rig.control;
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto original = rig.clips().front().file;
    const auto fileId = original.getFileIdentifier();
    const auto oldFile = control.getWorkingFolder().getChildFile ("First.lmrec");
    expect (control.saveAs (oldFile).wasOk() && control.getFile() == oldFile
            && rig.clips().front().file == original && original.getFileIdentifier() == fileId);
    const auto newFile = rig.temp.path.getChildFile ("copy/Second.lmrec");
    expect (control.setFades (rig.clips().front().id, 0, 6) && control.saveAs (newFile).wasOk());
    const auto copy = rig.clips().front().file;
    expect (copy.getParentDirectory() == newFile.getSiblingFile ("Audio Files") && copy.hasIdenticalContentTo (original));
    expect (fileId != 0 && original.getFileIdentifier() == fileId && copy.getFileIdentifier() != fileId);
    expect (control.open (oldFile).wasOk() && rig.clips().size() == 1 && rig.clips().front().file == original && rig.clips().front().fadeOut == 0);
    expect (control.open (newFile).wasOk() && rig.clips().size() == 1 && rig.clips().front().file == copy && rig.clips().front().fadeOut == 6);

    beginTest ("a take deleted outside LiveMix never blocks a save, in place, as a copy or the first time");
    control.newSession();
    expect (rig.take() && rig.take() && rig.clips().size() == 2);
    if (rig.clips().size() != 2) return;
    const auto saved = rig.temp.path.getChildFile ("missing/Vocal.lmrec");
    expect (control.saveAs (saved).wasOk());
    const auto lost = rig.clips().back().file, kept = rig.clips().front().file;
    expect (lost.deleteFile() && kept.existsAsFile());
    expect (control.setFades (rig.clips().back().id, 0, 6) && control.save().wasOk());   // its region still there
    control.setSelection ({ 64, 128, { control.getSession().tracks.front().id } });
    expect (control.remove() && rig.clips().size() == 1 && control.save().wasOk());      // only undo holds it now
    const auto elsewhere = rig.temp.path.getChildFile ("missing copy/Vocal.lmrec");
    expect (control.saveAs (elsewhere).wasOk()
            && rig.clips().front().file.getParentDirectory() == elsewhere.getSiblingFile ("Audio Files"));
    expect (control.undo() && rig.clips().size() == 2 && rig.clips().back().file == lost);   // keeps its old path
    control.newSession();
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto unsaved = rig.clips().front().file;
    expect (unsaved.deleteFile() && control.saveAs (rig.temp.path.getChildFile ("missing first/Vocal.lmrec")).wasOk()
            && rig.clips().front().file == unsaved && ! control.isDirty());
}

void StudioTests::recordingEdits()
{
    beginTest ("recording rejects timeline and history edits while copy, selection and track buttons work");
    RecordingSession rig;
    auto& control = rig.control;
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    const auto original = rig.clips().front();
    const auto track = control.getSession().tracks.front().id;
    expect (control.setFades (original.id, 5, 6) && control.undo() && control.canUndo() && control.canRedo());
    expect (control.record().isEmpty() && control.isRecording());
    control.setSelection ({ 5, 13, { track } });
    expect (control.copy());
    control.setSelection ({ 17, 29, { track } });
    expect (control.getSelection().start == 17 && control.getSelection().end == 29);
    int changes = 0;
    control.onChanged = [&] { ++changes; };
    expect (! control.beginGesture());
    expect (! control.split()); expect (! control.cut()); expect (! control.paste()); expect (! control.remove());
    expect (! control.canUndo() && ! control.canRedo());
    expect (! control.undo()); expect (! control.redo());
    expect (! control.moveClip (original.id, 7)); expect (! control.trimStart (original.id, 3));
    expect (! control.trimEnd (original.id, 56)); expect (! control.setFades (original.id, 3, 4));
    control.endGesture();
    expect (changes == 0 && rig.clips().size() == 1 && rig.clips().front().id == original.id
            && rig.clips().front().position == 0 && rig.clips().front().length == 64
            && rig.clips().front().fadeIn == 0 && rig.clips().front().fadeOut == 0);
    control.onChanged = {};
    const bool channelOn = control.isChannelOn (track);
    control.setRecArm (track, false);
    control.setSolo (track, true);
    control.setMute (track, true);
    control.toggleChannelOn (track);
    const auto& header = control.getSession().tracks.front();
    expect (control.isRecording() && ! header.recArm && header.solo && header.mute && control.isChannelOn (track) != channelOn);
    rig.render();
    control.togglePlay();
    expect (! control.isRecording() && rig.clips().size() == 2 && control.getPlayhead() == 128);
    control.setPlayhead (160);
    expect (control.paste() && rig.clips().back().position == 160 && rig.clips().back().sourceStart == 5 && rig.clips().back().length == 8);
    expect (control.beginGesture() && control.moveClip (original.id, 8));
    control.endGesture();
    expect (control.undo() && rig.clips().front().position == 0);

    beginTest ("removing a recording mic closes its duplicate's overdub before it can erase the rest of the old take");
    control.newSession();
    expect (rig.take() && rig.take() && rig.clips().size() == 2);
    if (rig.clips().size() != 2) return;
    const auto later = rig.clips().back().file;
    const auto other = rig.doc.addChannel();
    control.syncChannels();
    const auto duplicate = control.duplicateTrack (track);
    control.setRecArm (track, false);
    control.setRecArm (duplicate, true);
    control.setPlayhead (0);
    expect (! duplicate.isNull() && control.record().isEmpty());
    rig.doc.renameChannel (other, "Guest");
    rig.doc.setChannelInput (other, 0, true);
    control.syncChannels();
    expect (control.isRecording());
    rig.render();
    rig.doc.removeChannel (track);
    control.syncChannels();
    expect (! control.isRecording() && control.getPlayhead() == 64);
    rig.render();
    control.stop();
    const auto* kept = control.getSession().findTrack (duplicate);
    expect (kept && ! kept->hasChannel && kept->clips.size() == 2 && kept->clips.front().length == 64
            && kept->clips[1].file == later && kept->clips[1].position == 64 && kept->clips[1].length == 64);
}

void StudioTests::deviceRate()
{
    beginTest ("opening and starting a device preserve the seconds of the cursor and selection before the first take");
    RecordingSession rig;
    auto& c = rig.control;
    c.newSession();
    const auto track = c.getSession().tracks.front().id;
    c.setSelection ({ 480000, 576000, { track } });
    rig.mix.prepare (96000, 64);
    c.windowOpened();
    expect (c.getSession().sampleRate == 96000 && c.getPlayhead() == 960000 && c.getSelection().end == 1152000);
    expect (! c.getSession().rateEstablished && ! c.isDirty());
    std::thread deviceStart ([&] { rig.mix.prepare (44100, 64); });
    deviceStart.join();
    expect (dispatchUntil ([&] { return c.getSession().sampleRate == 44100; }));
    expect (c.getSelection().start == 441000 && c.getSelection().end == 529200 && c.getPlayhead() == 441000);
    expect (rig.take() && rig.clips().size() == 1);
    if (rig.clips().empty()) return;
    auto reader = readWave (rig.clips().front().file);
    expect (rig.clips().front().position == 441000 && reader && reader->bitsPerSample == 24 && reader->sampleRate == 44100);
    rig.mix.prepare (96000, 64);
    expect (c.record().contains ("44100") && c.getSession().sampleRate == 44100);
    expect (c.undo() && ! c.getSession().rateEstablished && c.getSession().sampleRate == 96000 && c.getPlayhead() == 960000);
}

void StudioTests::punchIn()
{
    beginTest ("a refused punch keeps audible playback and its stop origin; an armed punch starts at the cursor");
    RecordingSession rig;
    auto& c = rig.control;
    auto session = c.getSession();
    const auto id = session.tracks.front().id;
    session.tracks.front().clips = { wave (rig.temp.path, "Guide", 0.375f, 0, 1, 48000) };
    const auto file = rig.temp.path.getChildFile ("punch/Session.lmrec");
    expect (SessionFile::save (session, file).wasOk() && c.open (file).wasOk());
    juce::AudioBuffer<float> out (2, 64);
    const auto render = [&] { rig.mix.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64); };
    for (const auto rate : { 44100, 48000 })
    {
        rig.mix.prepare (rate, 64);
        c.setPlayhead (100);
        c.setRecArm (id, rate != 48000);
        c.togglePlay();
        render();
        const auto before = c.getPlayhead();
        const auto refusal = c.record();
        expect (refusal.isNotEmpty() && (rate == 48000 || (refusal.contains ("44100") && refusal.contains ("48000"))));
        expect (c.isPlaying() && ! c.isRecording() && c.getPlayhead() == before);
        render();
        expect (c.getPlayhead() > before && out.getSample (0, 40) == 0.375f);
        c.stop();
        expect (c.getPlayhead() == 100);
    }
    c.setRecArm (id, true);
    c.togglePlay(); render();
    const auto blockedAudioFolder = file.getSiblingFile ("Audio Files");
    expect (blockedAudioFolder.create().wasOk());
    const auto beforeDiskError = c.getPlayhead();
    expect (c.record().isNotEmpty() && c.isPlaying() && ! c.isRecording());
    render();
    expect (out.getSample (0, 40) == 0.375f && c.getPlayhead() > beforeDiskError);
    expect (blockedAudioFolder.deleteFile());
    const auto punch = c.getPlayhead();
    expect (c.record().isEmpty() && c.isRecording());
    render(); c.stop();
    expect (rig.clips().size() == 3 && rig.clips()[1].position == punch && c.getPlayhead() == punch + 64);
}

void StudioTests::folders()
{
    RecordingSession rig;
    auto& c = rig.control;
    const auto parent = rig.temp.path.getChildFile ("Sessions");
    const auto folder = parent.getChildFile ("  First session");
    beginTest ("empty folder immediately owns a clean v2 session with a sanitised name and the current mics");
    expect (c.getSessionChooserDirectory() == rig.temp.path);
    expect (folder.createDirectory().wasOk());
    rig.doc.addChannel();
    rig.mix.prepare (44100, 64);
    expect (c.useFolder (folder).wasOk() && c.getFile() == folder.getChildFile ("First session.lmrec"));
    Session disk;
    expect (SessionFile::load (c.getFile(), disk).wasOk() && disk.sampleRate == 44100 && disk.tracks.size() == 2);
    expect (! c.isDirty() && c.getSessionChooserDirectory() == parent);
    rig.settings.saveIfNeeded();
    LiveMixSettings again (rig.temp.path.getChildFile ("settings"));
    expectEquals (again.getStudioSessionDirectory(), folder.getFullPathName());

    beginTest ("direct session files take priority, newest first; a failed open preserves the active session");
    const auto newer = folder.getChildFile ("Second.lmrec");
    disk.playhead = 190;
    expect (SessionFile::save (disk, newer).wasOk());
    expect (c.getFile().setLastModificationTime (juce::Time::getCurrentTime() - juce::RelativeTime::days (1)));
    expect (c.useFolder (folder).wasOk() && c.getFile() == newer && c.getPlayhead() == 190 && ! c.isDirty());
    const auto broken = folder.getChildFile ("Broken.lmrec");
    expect (broken.replaceWithText ("{") && broken.setLastModificationTime (juce::Time::getCurrentTime() + juce::RelativeTime::days (1)));
    expect (c.useFolder (folder).failed() && c.getFile() == newer && c.getPlayhead() == 190);
    expect (c.useFolder (broken).failed() && c.getFile() == newer);

    beginTest ("새로 만들기 never opens a session already in the folder; 불러오기 starts in the last session's own folder");
    expect (c.getLastSessionDirectory() == folder);
    expect (c.useFolder (folder, false).wasOk());
    const auto made = c.getFile().getParentDirectory();
    expect (made.getParentDirectory() == folder && made.getFileName().startsWith (juce::String::fromUTF8 ("레코딩_"))
            && c.getFile().existsAsFile() && newer.existsAsFile() && c.getPlayhead() == 0);
    expect (c.getLastSessionDirectory() == made);
    const auto empty = parent.getChildFile ("Empty");
    expect (empty.createDirectory().wasOk() && c.useFolder (empty, false).wasOk() && c.getFile() == empty.getChildFile ("Empty.lmrec"));

    beginTest ("a nonempty parent gets distinct dated child sessions; missing remembered folders use the recording default's nearest parent");
    expect (c.useFolder (parent).wasOk());
    const auto first = c.getWorkingFolder();
    expect (first.getParentDirectory() == parent && first.getFileName().startsWith (juce::String::fromUTF8 ("레코딩_")));
    expect (c.getFile() == first.getChildFile (first.getFileName() + ".lmrec") && c.getFile().existsAsFile());
    expect (c.useFolder (parent).wasOk() && c.getWorkingFolder() != first && first.isDirectory());
    expect (c.getSessionChooserDirectory() == parent && c.getFile().existsAsFile());
    rig.settings.setStudioSessionDirectory (parent.getChildFile ("gone").getFullPathName());
    expect (c.getSessionChooserDirectory() == rig.temp.path && c.getLastSessionDirectory() == rig.temp.path);
}

void StudioTests::backups()
{
    beginTest ("only persisted session contents trigger backup, including edits during a take; failed writes retry after a normal save");
    RecordingSession rig;
    auto& c = rig.control;
    const auto folder = rig.temp.path.getChildFile ("Voice");
    expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
    const auto backups = folder.getChildFile ("Session File Backups");
    const juce::Time start (2026, 11, 9, 10, 0);
    const auto tick = [&] (int step) { c.backupIfChanged (start + juce::RelativeTime::minutes (3 * step)); };
    const auto fileAt = [&] (int step) {
        return backups.getChildFile ("Voice.bak." + (start + juce::RelativeTime::minutes (3 * step)).formatted ("%Y-%m-%d_%H-%M-%S") + ".lmrec");
    };
    const auto id = c.getSession().tracks.front().id;
    c.windowOpened();
    tick (0);
    expect (! backups.exists());
    rig.arm();   // ● is not session content: no backup, no unsaved change
    tick (0);
    expect (! backups.exists() && ! c.isDirty());
    expect (c.record().isEmpty());
    rig.render();
    tick (1);
    expect (! backups.exists());
    c.setTrackHeight (id, 100);
    tick (2);
    Session snapshot;
    expect (SessionFile::load (fileAt (2), snapshot).wasOk() && snapshot.length() == 0 && snapshot.tracks[0].height == 100);
    c.stop();
    expect (c.save().wasOk() && ! c.isDirty());
    const auto held = folder.getChildFile ("held");
    expect (backups.moveFileTo (held) && backups.create().wasOk());
    juce::String warning;
    c.onMessage = [&] (const auto& line) { warning = line; };
    tick (3);
    expect (warning.contains (backups.getFullPathName()));
    expect (backups.deleteFile() && held.moveFileTo (backups));
    tick (4);
    tick (5);
    expect (fileAt (4).existsAsFile() && ! fileAt (5).exists() && ! c.isDirty());

    beginTest ("the 16th snapshot removes the oldest matching filename and leaves other files intact");
    const juce::StringArray others { "Other.bak.2001-01-01_00-00-00.lmrec", "Voice.bak.2001-02-30_00-00-00.lmrec",
                                    "Voice.bak.2001-01-01_00-00-00.copy.lmrec", "Voice.bak.2001-01-01_00-00-00.txt" };
    for (const auto& other : others) expect (backups.getChildFile (other).replaceWithText ("keep"));
    for (int step = 6; step < 20; ++step)
    {
        c.setTrackHeight (id, 100 + step);
        tick (step);
    }
    expect (! fileAt (2).exists() && fileAt (4).existsAsFile() && fileAt (19).existsAsFile());
    expectEquals (backups.getNumberOfChildFiles (juce::File::findFiles), 15 + others.size());
    for (const auto& other : others) expectEquals (backups.getChildFile (other).loadFileAsString(), juce::String ("keep"));
    c.windowClosed();
    c.setTrackHeight (id, 300);
    tick (20);
    expect (! fileAt (20).exists());
    expect (c.useFolder (folder).wasOk());
    c.windowOpened();
    tick (21);   // reopening the original compares against the most recent backup in this run
    expect (fileAt (21).existsAsFile());

    beginTest ("opening a backup in a moved session resolves Audio Files and saves recovered changes to the original");
    const auto oldFile = c.getFile();
    const auto relativeTake = rig.clips().front().file.getRelativePathFrom (folder);
    const auto json = juce::JSON::parse (fileAt (19));
    expect (json["version"] == juce::var (2) && json["originalSessionFile"].toString() == oldFile.getFileName()
            && json["tracks"][0]["clips"][0]["file"].toString() == relativeTake.replaceCharacter ('\\', '/'));
    c.newSession();
    const auto moved = rig.temp.path.getChildFile ("Moved");
    expect (folder.moveFileTo (moved));
    const auto original = moved.getChildFile (oldFile.getFileName());
    const auto backup = moved.getChildFile (fileAt (19).getRelativePathFrom (folder));
    const auto unchanged = backup.loadFileAsString();
    expect (c.open (backup).wasOk() && c.getFile() == original && c.isFromBackup() && ! c.isDirty());
    expect (c.getSession().tracks.front().height == 119 && ! rig.clips().empty()
            && rig.clips().front().file == moved.getChildFile (relativeTake) && rig.clips().front().file.existsAsFile());
    expect (c.save().wasOk() && ! c.isDirty() && ! c.isFromBackup() && unchanged == backup.loadFileAsString());
    expect (SessionFile::load (original, snapshot).wasOk() && snapshot.tracks[0].height == 119
            && ! juce::JSON::parse (original).hasProperty ("originalSessionFile"));
}

void StudioTests::heightsAndStop()
{
    RecordingSession rig;
    auto& c = rig.control;
    const auto id = c.getSession().tracks.front().id;
    const auto file = rig.temp.path.getChildFile ("Height/Height.lmrec");
    beginTest ("track height is clamped, saved and independent of edit history and channel sync");
    c.setTrackHeight (id, 10);
    expect (c.getSession().findTrack (id)->height == 56 && c.isDirty() && ! c.canUndo());
    expect (c.saveAs (file).wasOk());
    c.setMute (id, true);
    const auto added = rig.doc.addChannel();
    c.syncChannels();
    expect (c.getSession().findTrack (added)->height == 92);
    c.setTrackHeight (added, 151);
    c.setTrackHeight (id, 1000);
    expect (c.undo() && ! c.canUndo() && c.getSession().findTrack (id)->height == Track::maxHeight && c.getSession().findTrack (added)->height == 151);
    expect (c.redo() && c.getSession().findTrack (id)->height == Track::maxHeight && c.getSession().findTrack (added)->height == 151);
    expect (c.save().wasOk() && c.open (file).wasOk() && c.getSession().findTrack (added)->height == 151);
    auto json = juce::JSON::parse (file);
    json["tracks"][0].getDynamicObject()->removeProperty ("height");
    json["tracks"][1].getDynamicObject()->setProperty ("height", juce::int64 (1) << 40);
    expect (file.replaceWithText (juce::JSON::toString (json)) && c.open (file).wasOk());
    expect (c.getSession().findTrack (id)->height == 92 && c.getSession().findTrack (added)->height == Track::maxHeight);

    beginTest ("local record key defaults to R, an explicit clear stays empty, and an earlier binding survives reopening");
    const auto prefs = rig.temp.path.getChildFile ("settings");
    expectEquals (rig.settings.getStudioRecordHotkey(), juce::String ("R"));
    rig.settings.setStudioRecordHotkey ({});
    rig.settings.saveIfNeeded();
    expect (LiveMixSettings (prefs).getStudioRecordHotkey().isEmpty());
    rig.settings.setStudioRecordHotkey ("ctrl + alt + F9");
    rig.settings.saveIfNeeded();
    expectEquals (LiveMixSettings (prefs).getStudioRecordHotkey(), juce::String ("ctrl + alt + F9"));

    beginTest ("every playback stop updates the insertion point; both settings advance to the end of a take");
    expect (c.getReturnToStart());
    for (const bool back : { true, false })
    {
        c.windowOpened();
        c.setReturnToStart (back);
        c.setPlayhead (500);
        for (int stop = 0; stop < 4; ++stop)
        {
            c.setPlayhead (500);
            c.togglePlay();
            rig.render();
            if (stop == 0) c.stop();
            if (stop == 1) c.togglePlay();
            if (stop == 2) rig.mix.prepare (48000, 64);   // device reopen, even at the same rate
            if (stop == 3) c.windowClosed();
            const Frames expected = back ? 500 : 564;
            expect (! c.isPlaying() && c.getPlayhead() == expected && c.getSelection().start == expected && c.getSelection().end == expected);
        }
        c.windowOpened();
        c.setPlayhead (2000);
        expect (rig.take() && c.getPlayhead() == 2064 && c.getSelection().start == 2064);
    }
    rig.settings.saveIfNeeded();
    expect (! LiveMixSettings (prefs).getStudioReturnToStart());
}

void StudioTests::imports()
{
    beginTest ("44.1 kHz mono/stereo convert to 48 kHz PCM24 at the selected insertion point, sorted into successive tracks");
    RecordingSession rig;
    auto& c = rig.control;
    const auto session = rig.temp.path.getChildFile ("Import");
    const auto sources = rig.temp.path.getChildFile ("Sources");
    const auto audio = session.getChildFile ("Audio Files");
    rig.doc.addChannel();
    expect (session.createDirectory().wasOk() && sources.createDirectory().wasOk() && c.useFolder (session).wasOk());
    const auto row0 = c.getSession().tracks.front().id;
    const auto row1 = c.duplicateTrack (row0);
    expect (! row1.isNull() && c.save().wasOk() && c.open (c.getFile()).wasOk());
    const auto signal = [] (int channel, int frame, int rate) {
        return static_cast<float> (0.3 * std::sin (juce::MathConstants<double>::twoPi * (channel + 1) * 440 * frame / rate));
    };
    const auto sine = [&] (const char* filename, int rate, int channels, int frames)
    {
        const auto file = sources.getChildFile (filename);
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> out = file.createOutputStream();
        auto writer = wav.createWriterFor (out, juce::AudioFormatWriterOptions().withNumChannels (channels)
                                            .withBitsPerSample (24).withSampleRate (rate));
        juce::AudioBuffer<float> samples (channels, frames);
        for (int ch = 0; ch < channels; ++ch)
            for (int i = 0; i < frames; ++i)
                samples.setSample (ch, i, signal (ch, i, rate));
        expect (writer && writer->writeFromAudioSampleBuffer (samples, 0, frames));
        return file;
    };
    const auto mono = sine ("A.wav", 44100, 1, 44100), stereo = sine ("B.wav", 44100, 2, 88200);
    const auto multi = sine ("Z.wav", 48000, 4, 12000);
    expect (audio.createDirectory().wasOk());
    const auto collision = audio.getChildFile ("A.wav");
    expect (collision.replaceWithText ("keep"));
    juce::String warning;
    std::vector<int> progress;
    bool warnedDuringImport = false;
    juce::String finalWarnings;
    c.onMessage = [&] (const auto& line) { warning = line; warnedDuringImport = c.isImporting(); };
    c.onImportProgress = [&] (int value, const auto& warnings) { progress.push_back (value); finalWarnings = warnings; };
    const auto finish = [&] { return dispatchUntil ([&] { return ! c.isImporting(); }); };
    const auto& tracks = c.getSession().tracks;
    expect (c.getImportFolder() == session && ! c.getSession().rateEstablished);
    c.setSelection ({ 1500, 3200, { row1 } });
    c.importAudio ({ multi, stereo, mono });
    expect (c.isImporting() && c.record().isNotEmpty() && ! c.isRecording());
    c.importAudio ({ mono });   // already importing
    expect (finish() && c.isDirty() && c.getSession().rateEstablished && c.getSession().sampleRate == 48000);
    expect (warning == trf ("트랙이 모자라 {0}개 파일은 불러오지 않았습니다.", "1"));
    expect (c.getImportFolder() == sources && ! audio.getChildFile ("Z.wav").exists());
    expect (progress.size() >= 3 && progress.front() == 0 && progress[progress.size() - 2] == 100 && progress.back() == -1
            && std::adjacent_find (progress.begin(), progress.end() - 1, std::greater_equal<int>()) == progress.end() - 1);
    expect (tracks[0].clips.empty() && tracks[1].clips.size() == 1 && tracks[2].clips.size() == 1);
    if (tracks[1].clips.empty() || tracks[2].clips.empty()) return;
    const auto monoCopy = tracks[1].clips[0], stereoCopy = tracks[2].clips[0];
    for (int width : { 1, 2 })
    {
        const auto& clip = tracks[static_cast<size_t> (width)].clips[0];
        auto reader = readWave (clip.file);
        expect (clip.name == (width == 1 ? "A" : "B") && clip.position == 1500 && clip.length == 48000 * width);
        expect (clip.file.getParentDirectory() == audio && clip.file != collision && clip.fileChannels == width);
        expect (reader && reader->sampleRate == 48000 && reader->bitsPerSample == 24
                && reader->numChannels == static_cast<unsigned> (width) && reader->lengthInSamples == clip.length);
        if (! reader) return;
        const auto samples = decoded (*reader);
        for (int ch = 0; ch < width; ++ch)
            expectWithinAbsoluteError (samples.getSample (ch, 12013), signal (ch, 12013, 48000), 0.0001f);
    }
    expect (collision.loadFileAsString() == "keep");
    expect (c.undo() && ! c.canUndo() && ! c.isDirty() && ! c.getSession().rateEstablished && c.getSession().length() == 0);
    expect (c.redo() && tracks[1].clips.front().id == monoCopy.id && tracks[2].clips.front().id == stereoCopy.id);

    beginTest ("a broken file reports its path, the next file overwrites in place and keeps the first two channels at equal rate");
    const auto broken = sources.getChildFile ("Bad.flac");
    expect (broken.replaceWithText ("broken"));
    c.setSelection ({ 9000, 9000, {} });
    c.importAudio ({ multi, broken });
    expect (finish() && warnedDuringImport && finalWarnings == warning
            && warning == trf ("오디오를 불러올 수 없습니다. {0}", broken.getFullPathName()));
    expect (tracks[0].clips.empty() && tracks[1].clips.size() == 3 && tracks[2].clips.front().id == stereoCopy.id);
    if (tracks[1].clips.size() != 3) return;
    const auto& punch = tracks[1].clips[1];
    expect (punch.position == 9000 && punch.length == 12000 && punch.file == audio.getChildFile ("Z.wav") && punch.fileChannels == 2);
    expect (tracks[1].clips[0].end() == 9000 && tracks[1].clips[2].position == 21000 && tracks[1].clips[2].end() == monoCopy.end());
    auto reader = readWave (punch.file);
    expect (reader && reader->numChannels == 2 && reader->bitsPerSample == 24 && reader->sampleRate == 48000);
    if (! reader) return;
    auto samples = decoded (*reader);
    for (int ch = 0; ch < 2; ++ch)
        expectWithinAbsoluteError (samples.getSample (ch, 5013), signal (ch, 5013, 48000), 1.0e-6f);
    reader.reset();
    expect (c.undo() && tracks[1].clips.size() == 1 && tracks[1].clips.front().id == monoCopy.id);

    beginTest ("closing during import drops the entire batch, removes its new WAVs and preserves earlier files and undo history");
    c.windowOpened();
    c.setSelection ({ 0, 0, { row0 } });
    const auto existing = audio.findChildFiles (juce::File::findFiles, false, "*");
    bool closed = false;
    c.onImportProgress = [&] (int percent, const juce::String&)
    {
        if (percent >= 50 && ! closed)
        {
            closed = true;
            expect (audio.getNumberOfChildFiles (juce::File::findFiles) > existing.size());
            c.windowClosed();
        }
    };
    c.importAudio ({ stereo, mono });
    expect (finish() && closed && tracks[0].clips.empty() && tracks[1].clips.size() == 1 && c.canRedo());
    expectEquals (audio.getNumberOfChildFiles (juce::File::findFiles), existing.size());
    for (const auto& old : existing) expect (old.existsAsFile());
    rig.arm();
    expect (c.record().isEmpty());
    c.importAudio ({ mono });
    expect (c.isRecording() && ! c.isImporting());
    c.stop();
    rig.settings.saveIfNeeded();
    expectEquals (LiveMixSettings (rig.temp.path.getChildFile ("settings")).getStudioImportDirectory(), sources.getFullPathName());

    beginTest ("a WAV holds at most its own size: a stream's unset size (0xFFFFFFFF) and a copy cut short import only the audio they have");
    juce::MemoryBlock bytes;
    expect (stereo.loadFileAsData (bytes));   // 2 s at 44.1 kHz, stereo 24-bit
    const auto* raw = static_cast<const char*> (bytes.getData());
    const auto dataBytes = static_cast<juce::uint32> (88200 * 6);
    size_t data = 0;
    for (size_t p = 12; p + 8 <= bytes.getSize() && data == 0; ++p)
        if (std::memcmp (raw + p, "data", 4) == 0 && juce::ByteOrder::littleEndianInt (raw + p + 4) == dataBytes) data = p;
    expect (data > 0);
    if (data == 0) return;
    const auto cut = sources.getChildFile ("Cut.wav");
    expect (cut.replaceWithData (raw, data + 8 + 44100 * 6));   // the first second; the header still says two
    juce::MemoryBlock piped (bytes);   // as FFmpeg writes to a pipe: the RIFF and data sizes left at 0xFFFFFFFF
    std::memset (static_cast<char*> (piped.getData()) + 4, 0xff, 4);
    std::memset (static_cast<char*> (piped.getData()) + data + 4, 0xff, 4);
    const auto stream = sources.getChildFile ("Stream.wav");
    expect (stream.replaceWithData (piped.getData(), piped.getSize()));
    c.setSelection ({ 960000, 960000, { row0 } });   // 20 s, past every clip
    c.importAudio ({ cut, stream });
    expect (finish());
    for (const auto& [label, frames] : { std::pair<const char*, Frames> { "Cut", 48000 }, { "Stream", 96000 } })
    {
        bool found = false;
        for (const auto& track : c.getSession().tracks)
            for (const auto& clip : track.clips)
                if (clip.name == label)
                {
                    found = true;
                    // the header's few dozen bytes round up to a few frames at most, never the missing part as silence
                    expect (clip.position == 960000 && clip.length >= frames && clip.length < frames + 64,
                            juce::String (label) + ": " + juce::String (clip.length));
                    auto copy = readWave (clip.file);
                    expect (copy && copy->lengthInSamples == clip.length);
                    if (copy)
                        expectWithinAbsoluteError (decoded (*copy).getSample (1, static_cast<int> (frames) - 2000),
                                                   signal (1, static_cast<int> (frames) - 2000, 48000), 0.0001f);
                }
        expect (found, label);
    }
}

static StudioTests duplicateGroup ("Duplicate track edits", &StudioTests::duplicateEdits);
static StudioTests duplicateFileGroup ("Duplicate track files", &StudioTests::duplicateFiles);
static StudioTests duplicateMediaGroup ("Duplicated regions", &StudioTests::duplicateMedia);
static StudioTests deviceTrackGroup ("Device input tracks", &StudioTests::deviceTracks);
static StudioTests deviceInputGroup ("Device input recording", &StudioTests::deviceInputs);
static StudioTests reopenArmedInputsGroup ("Reopen armed inputs", &StudioTests::reopenArmedInputs);
static StudioTests mixerStereoPairsGroup ("Mixer stereo input pairs", &StudioTests::mixerStereoPairs);
static StudioTests duplicateOfflineTracksGroup ("Duplicate offline tracks", &StudioTests::duplicateOfflineTracks);
static StudioTests overdubGroup ("Overdub", &StudioTests::overdub);
static StudioTests importGroup ("Audio import", &StudioTests::imports);
static StudioTests folderGroup ("Session folders", &StudioTests::folders);
static StudioTests backupGroup ("Automatic backups", &StudioTests::backups);
static StudioTests heightGroup ("Heights and transport", &StudioTests::heightsAndStop);
static StudioTests modelGroup ("Edit and History", &StudioTests::edits);
static StudioTests fileGroup ("SessionFile", &StudioTests::files);
static StudioTests channelGroup ("syncTracks", &StudioTests::channels);
static StudioTests peakGroup ("Peaks", &StudioTests::peaks);
static StudioTests engineGroup ("Engine", &StudioTests::engine);
static StudioTests exportGroup ("Export", &StudioTests::exports);
static StudioTests soloBounceGroup ("Solo bounce", &StudioTests::soloBounce);
static StudioTests controllerGroup ("Controller", &StudioTests::controller);
static StudioTests takeNumberGroup ("Take numbering", &StudioTests::takeNumbers);
static StudioTests firstSaveGroup ("First save", &StudioTests::firstSave);
static StudioTests rollbackGroup ("Save rollback", &StudioTests::saveRollback);
static StudioTests savedCopyGroup ("Saved copy", &StudioTests::savedCopy);
static StudioTests recordingEditGroup ("Recording edit lock", &StudioTests::recordingEdits);
static StudioTests rateGroup ("Device rate", &StudioTests::deviceRate);
static StudioTests punchGroup ("Punch in", &StudioTests::punchIn);
}
