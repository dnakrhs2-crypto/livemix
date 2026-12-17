#include "StudioModel.h"
#include "../Localisation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>

namespace gocue::livemix::studio
{
namespace
{
constexpr auto maxFrame = std::numeric_limits<Frames>::max();

template <typename Items>
auto findById (Items& items, const juce::Uuid& id)
{
    return std::find_if (items.begin(), items.end(), [&] (const auto& item) { return item.id == id; });
}

juce::String markerName (const juce::String& name)
{
    juce::String line;
    for (auto c : name.replace ("\r\n", "\n"))
        line += (c >= '\t' && c <= '\r') || c == 0x85 || c == 0x2028 || c == 0x2029 ? ' ' : c;
    return line.trim().substring (0, 100).trimEnd();
}

void sortMarkers (Session& s)
{
    std::stable_sort (s.markers.begin(), s.markers.end(),
                      [] (const Marker& a, const Marker& b) { return a.position < b.position; });
}

juce::String trackName (const juce::String& channelName, int duplicateNumber)
{
    return duplicateNumber == 0 ? channelName : channelName + " " + juce::String (duplicateNumber);
}

bool validDeviceInput (juce::int64 first, bool stereo) noexcept
{
    return first >= 0 && first < MixSession::maxDeviceChannels - (stereo ? 1 : 0);
}

juce::String deviceTrackName (const Track& t)
{
    return trackName (trf ("입력 {0}", deviceChannelLabel (t.deviceInputFirst, t.stereo)), t.duplicateNumber);
}

template <typename S>
auto locateClip (S& session, const juce::Uuid& id) -> decltype (session.findClip (id))
{
    for (auto& track : session.tracks)
        for (auto& clip : track.clips)
            if (clip.id == id)
                return { &track, &clip };
    return {};
}

Clip slice (const Clip& source, Frames first, Frames last)
{
    auto part = source;
    part.position = first;
    part.sourceStart += first - source.position;
    part.length = last - first;
    part.fadeIn = first == source.position ? std::min (source.fadeIn, part.length) : 0;
    part.fadeOut = last == source.end() ? std::min (source.fadeOut, part.length) : 0;
    return part;
}

bool eraseRange (Track& track, Frames first, Frames last)
{
    auto& clips = track.clips;
    auto it = std::lower_bound (clips.begin(), clips.end(), first,
                                [] (const Clip& c, Frames f) { return c.end() <= f; });
    if (first >= last || it == clips.end() || it->position >= last)
        return false;
    while (it != clips.end() && it->position < last)
    {
        const bool keepLeft = it->position < first;
        if (it->end() > last)
        {
            auto right = slice (*it, last, it->end());
            if (keepLeft)
            {
                *it = slice (*it, it->position, first);
                right.id = juce::Uuid();
                clips.insert (it + 1, std::move (right));
            }
            else
                *it = std::move (right);
            break;
        }
        if (keepLeft)
        {
            *it = slice (*it, it->position, first);
            ++it;
        }
        else
            it = clips.erase (it);
    }
    return true;
}

void insertSorted (Track& track, Clip clip)
{
    auto it = std::lower_bound (track.clips.begin(), track.clips.end(), clip.position,
                                [] (const Clip& c, Frames f) { return c.position < f; });
    track.clips.insert (it, std::move (clip));
}

bool splitAt (Track& track, Frames at)
{
    auto& clips = track.clips;
    for (auto it = clips.begin(); it != clips.end() && it->position < at; ++it)
        if (at < it->end())
        {
            auto right = slice (*it, at, it->end());
            right.id = juce::Uuid();
            *it = slice (*it, it->position, at);
            clips.insert (it + 1, std::move (right));
            return true;
        }
    return false;
}

void fitFades (Clip& c)
{
    c.fadeIn = std::clamp (c.fadeIn, Frames (0), c.length);
    c.fadeOut = std::clamp (c.fadeOut, Frames (0), c.length - c.fadeIn);
}
}

juce::uint64 Track::deviceInputMask() const noexcept
{
    static_assert (MixSession::maxDeviceChannels <= 64);
    if (partner || ! validDeviceInput (deviceInputFirst, stereo)) return 0;
    return juce::uint64 (stereo ? 3 : 1) << deviceInputFirst;
}

bool Track::hasRecordingInput (juce::uint64 activeDeviceInputs) const noexcept
{
    if (partner) return false; // only the controller knows the current connection
    if (kind() != TrackKind::deviceInput) return hasChannel;
    const auto mask = deviceInputMask();
    return mask != 0 && (activeDeviceInputs & mask) == mask;
}

Track* Session::findTrack (const juce::Uuid& id) noexcept
{
    const auto it = findById (tracks, id);
    return it == tracks.end() ? nullptr : &*it;
}
const Track* Session::findTrack (const juce::Uuid& id) const noexcept
{
    const auto it = findById (tracks, id);
    return it == tracks.end() ? nullptr : &*it;
}
std::pair<Track*, Clip*> Session::findClip (const juce::Uuid& id) noexcept { return locateClip (*this, id); }
std::pair<const Track*, const Clip*> Session::findClip (const juce::Uuid& id) const noexcept { return locateClip (*this, id); }
Frames Session::length() const noexcept
{
    Frames end = 0;
    for (const auto& t : tracks)
        if (! t.clips.empty()) end = std::max (end, t.clips.back().end());
    return end;
}

namespace Edit
{
juce::String defaultMarkerName (const Session& s)
{
    auto n = s.markers.size() + 1;
    juce::String label;
    do { label = trf ("마커 {0}", n++); }
    while (std::any_of (s.markers.begin(), s.markers.end(), [&] (const Marker& m) { return m.name == label; }));
    return label;
}

juce::Uuid addMarker (Session& s, Frames at, const juce::String& name)
{
    if (at < 0) return juce::Uuid::null();
    auto label = markerName (name);
    if (label.isEmpty())
        label = defaultMarkerName (s);
    const juce::Uuid id;
    s.markers.push_back ({ id, at, label });
    sortMarkers (s);
    return id;
}

bool renameMarker (Session& s, const juce::Uuid& id, const juce::String& name)
{
    const auto it = findById (s.markers, id);
    if (it == s.markers.end()) return false;
    const auto label = markerName (name);
    if (label.isEmpty() || label == it->name) return false;
    it->name = label;
    return true;
}

bool moveMarker (Session& s, const juce::Uuid& id, Frames at)
{
    const auto it = findById (s.markers, id);
    at = std::max<Frames> (0, at);
    if (it == s.markers.end() || it->position == at) return false;
    it->position = at;
    sortMarkers (s);
    return true;
}

bool removeMarker (Session& s, const juce::Uuid& id)
{
    const auto it = findById (s.markers, id);
    if (it == s.markers.end()) return false;
    s.markers.erase (it);
    return true;
}

bool split (Session& s, const Selection& sel)
{
    bool changed = false;
    for (const auto& id : sel.tracks)
        if (auto* track = s.findTrack (id))
        {
            changed |= splitAt (*track, sel.start);
            if (sel.end > sel.start) changed |= splitAt (*track, sel.end);
        }
    return changed;
}

Clipboard copy (const Session& s, const Selection& sel)
{
    Clipboard result;
    if (! sel.isRange() || sel.start < 0) return result;
    result.length = sel.end - sel.start;
    for (const auto& id : sel.tracks)
    {
        auto& row = result.tracks.emplace_back();
        if (const auto* track = s.findTrack (id))
            for (const auto& clip : track->clips)
            {
                const auto first = std::max (sel.start, clip.position), last = std::min (sel.end, clip.end());
                if (last > first)
                {
                    auto part = slice (clip, first, last);
                    part.position -= sel.start;
                    row.push_back (std::move (part));
                }
            }
    }
    return result;
}
bool remove (Session& s, const Selection& sel)
{
    bool changed = false;
    if (sel.isRange())
        for (const auto& id : sel.tracks)
            if (auto* track = s.findTrack (id)) changed |= eraseRange (*track, sel.start, sel.end);
    return changed;
}
bool cut (Session& s, const Selection& sel, Clipboard& out)
{
    if (! sel.isRange()) return false;
    out = copy (s, sel);
    return remove (s, sel);
}
bool paste (Session& s, const Clipboard& board, const Selection& at)
{
    if (board.isEmpty() || at.tracks.empty() || at.start < 0 || board.length > maxFrame - at.start) return false;
    auto next = findById (s.tracks, at.tracks.front());
    bool changed = false;
    for (size_t i = 0; i < board.tracks.size(); ++i)
    {
        auto dest = next;
        if (at.tracks.size() > 1)
        {
            if (i >= at.tracks.size()) break;
            dest = findById (s.tracks, at.tracks[i]);
            if (dest == s.tracks.end()) continue;
        }
        else
        {
            if (next == s.tracks.end()) break;
            ++next;
        }
        changed |= eraseRange (*dest, at.start, at.start + board.length);
        for (auto clip : board.tracks[i])
        {
            clip.position += at.start;
            clip.id = juce::Uuid();
            insertSorted (*dest, std::move (clip));
            changed = true;
        }
    }
    return changed;
}
bool moveClip (Session& s, const juce::Uuid& id, Frames position)
{
    const auto [track, clip] = s.findClip (id);
    if (! clip) return false;
    position = std::clamp (position, Frames (0), maxFrame - clip->length);
    if (clip->position == position) return false;
    auto moved = *clip;
    track->clips.erase (track->clips.begin() + (clip - track->clips.data()));
    moved.position = position;
    eraseRange (*track, position, moved.end());
    insertSorted (*track, std::move (moved));
    return true;
}
bool trimStart (Session& s, const juce::Uuid& id, Frames start)
{
    const auto [track, c] = s.findClip (id);
    if (! c) return false;
    const auto index = c - track->clips.data();
    const auto limit = index == 0 ? Frames (0) : (c - 1)->end();
    start = std::clamp (start, std::max (limit, c->position - c->sourceStart), c->end());
    if (c->position == start) return false;
    c->sourceStart += start - c->position;
    c->length = c->end() - start;
    c->position = start;
    if (c->length == 0) track->clips.erase (track->clips.begin() + index);
    else
    {
        c->fadeOut = std::min (c->fadeOut, c->length);
        c->fadeIn = std::min (c->fadeIn, c->length - c->fadeOut);
    }
    return true;
}
bool trimEnd (Session& s, const juce::Uuid& id, Frames end)
{
    const auto [track, c] = s.findClip (id);
    if (! c) return false;
    const auto limit = c == &track->clips.back() ? maxFrame : (c + 1)->position;
    const auto length = std::clamp (std::clamp (end, c->position, limit) - c->position,
                                    Frames (0), c->fileLength - c->sourceStart);
    if (c->length == length) return false;
    c->length = length;
    if (length == 0) track->clips.erase (track->clips.begin() + (c - track->clips.data()));
    else fitFades (*c);
    return true;
}
bool setFades (Session& s, const juce::Uuid& id, Frames in, Frames out)
{
    auto* clip = s.findClip (id).second;
    if (! clip) return false;
    in = std::clamp (in, Frames (0), out == clip->fadeOut ? clip->length - out : clip->length);
    out = std::clamp (out, Frames (0), clip->length - in);
    if (in == clip->fadeIn && out == clip->fadeOut) return false;
    clip->fadeIn = in;
    clip->fadeOut = out;
    return true;
}
bool placeTake (Session& s, const juce::Uuid& id, const Clip& take)
{
    auto* track = s.findTrack (id);
    if (! track || take.position < 0 || take.sourceStart < 0 || take.sourceStart > take.fileLength
        || take.length <= 0 || take.length > take.fileLength - take.sourceStart || take.length > maxFrame - take.position)
        return false;
    auto clip = take;
    fitFades (clip);
    eraseRange (*track, clip.position, clip.end());
    insertSorted (*track, std::move (clip));
    s.rateEstablished = true;
    return true;
}

bool canAddTrack (const Session& s)
{
    return std::count_if (s.tracks.begin(), s.tracks.end(), [] (const Track& t) {
        return t.kind() == TrackKind::channelDuplicate || t.kind() == TrackKind::deviceInput;
    }) < Session::maxAddedTracks;
}

bool canDuplicateTrack (const Session& s, const juce::Uuid& id)
{
    const auto* track = s.findTrack (id);
    return track && ! track->partner && (track->kind() == TrackKind::deviceInput || track->hasChannel) && canAddTrack (s);
}

static juce::Uuid insertAddedTrack (Session& s, Track added)
{
    const bool device = added.kind() == TrackKind::deviceInput;
    std::set<int> numbers;
    auto position = s.tracks.end();
    for (auto it = s.tracks.begin(); it != s.tracks.end(); ++it)
    {
        if (device)
        {
            if (position == s.tracks.end() && ! it->hasChannel && it->kind() != TrackKind::deviceInput)
                position = it;
            if (it->deviceInputFirst == added.deviceInputFirst && it->stereo == added.stereo)
                numbers.insert (it->duplicateNumber);
        }
        else if (it->channelId == added.channelId)
        {
            position = it + 1;
            numbers.insert (it->duplicateNumber);
        }
    }
    added.duplicateNumber = numbers.count (0) ? 2 : 0;
    while (numbers.count (added.duplicateNumber)) ++added.duplicateNumber;
    added.name = device ? deviceTrackName (added) : trackName (s.findTrack (added.channelId)->name, added.duplicateNumber);
    return s.tracks.insert (position, std::move (added))->id;
}

juce::Uuid addInputTrack (Session& s, int first, bool stereo)
{
    if (! validDeviceInput (first, stereo) || ! canAddTrack (s)) return juce::Uuid::null();
    Track added;
    added.deviceInputFirst = first;
    added.stereo = stereo;
    added.channelId = juce::Uuid::null();
    added.hasChannel = false;
    return insertAddedTrack (s, std::move (added));
}

juce::Uuid duplicateTrack (Session& s, const juce::Uuid& id)
{
    if (! canDuplicateTrack (s, id)) return juce::Uuid::null();
    auto copy = *s.findTrack (id);
    copy.id = juce::Uuid();
    copy.recArm = copy.solo = copy.mute = false;
    for (auto& clip : copy.clips) clip.id = juce::Uuid();
    return insertAddedTrack (s, std::move (copy));
}

bool deleteTrack (Session& s, const juce::Uuid& id)
{
    const auto it = findById (s.tracks, id);
    if (it == s.tracks.end() || it->kind() == TrackKind::channel) return false;
    s.tracks.erase (it);
    return true;
}
}

void History::push (const Session& before)
{
    if (undoStack.size() == limit) undoStack.erase (undoStack.begin());
    undoStack.push_back (before);
    redoStack.clear();
}
namespace
{
bool restore (std::vector<Session>& from, std::vector<Session>& to, Session& current)
{
    if (from.empty()) return false;
    for (auto& track : from.back().tracks)   // the height and the ● are not edits: they stay as they are
    {
        if (track.partner) track.recArm = false; // only a live request may arm a restored partner
        if (const auto* now = current.findTrack (track.id))
        {
            track.height = now->height;
            if (! track.partner) track.recArm = now->recArm;
        }
    }
    to.push_back (std::move (current));
    current = std::move (from.back());
    from.pop_back();
    return true;
}
}
bool History::undo (Session& current) { return restore (undoStack, redoStack, current); }
bool History::redo (Session& current) { return restore (redoStack, undoStack, current); }
void History::clear() { undoStack.clear(); redoStack.clear(); }

bool syncTracks (Session& s, const std::vector<ChannelInfo>& channels)
{
    const auto live = std::min (channels.size(), static_cast<size_t> (MixSession::maxChannels));
    size_t next = 0;
    bool changed = false;
    for (size_t i = 0; i < live; ++i)
    {
        const auto& ch = channels[i];
        auto own = findById (s.tracks, ch.id);
        if (own != s.tracks.end() && own->partner) continue;
        if (own == s.tracks.end())
        {
            auto& t = s.tracks.emplace_back();
            t.id = t.channelId = ch.id;
            own = s.tracks.end() - 1;
            changed = true;
        }
        const auto place = [&] (auto it)
        {
            const auto dest = s.tracks.begin() + next++;
            if (it != dest)
            {
                std::rotate (dest, it, it + 1);   // keep the relative order of all the other tracks
                changed = true;
            }
            const auto name = trackName (ch.name, dest->duplicateNumber);
            if (! dest->hasChannel || dest->name != name || dest->stereo != ch.stereo)
            {
                dest->hasChannel = true;
                dest->name = name;
                dest->stereo = ch.stereo;
                changed = true;
            }
        };
        place (own);
        for (auto it = s.tracks.begin() + next; it != s.tracks.end(); ++it)
            if (it->kind() == TrackKind::channelDuplicate && it->channelId == ch.id) place (it);
    }
    for (auto it = s.tracks.begin() + next; it != s.tracks.end(); ++it)
    {
        if (it->kind() == TrackKind::deviceInput)
        {
            const auto name = deviceTrackName (*it);
            if (it->name != name) { it->name = name; changed = true; }
            const auto dest = s.tracks.begin() + next++;
            if (dest != it) { std::rotate (dest, it, it + 1); changed = true; }
        }
        else
        {
            changed |= it->hasChannel;
            it->hasChannel = false;
        }
    }
    return changed;
}

bool syncPartnerTracks (Session& s, const std::vector<PartnerPeer>& peers, std::vector<PartnerLink>& live)
{
    // Pin survivors before matching newcomers, even if the directory reversed its order.
    std::vector<PartnerLink> next;
    for (auto peer : peers)
    {
        peer.nickname = peer.nickname.trim();
        if (! peer.connected || ! peer.participantId || peer.nickname.isEmpty()
            || std::any_of (next.begin(), next.end(), [&] (const auto& l) { return l.peer.participantId == peer.participantId; }))
            continue;
        const auto old = std::find_if (live.begin(), live.end(), [&] (const auto& l) {
            return l.peer.participantId == peer.participantId && l.peer.connection == peer.connection;
        });
        auto& link = next.emplace_back();
        link.peer = peer;
        // An older snapshot can be full or contain another row with this ordinal.
        // Only an explicit delete suppresses matching when a row is missing.
        if (old != live.end() && (old->deletedByUser || s.findTrack (old->trackId)))
        {
            link.trackId = old->trackId;
            link.deletedByUser = old->deletedByUser;
        }
        if (next.size() == maxConnectedPartners) break;
    }
    for (const auto& old : live)
        if (std::none_of (next.begin(), next.end(), [&] (const auto& l) { return l.trackId == old.trackId; }))
            if (auto* t = s.findTrack (old.trackId)) t->recArm = false;

    bool changed = false;
    for (auto& link : next)
    {
        const auto& peer = link.peer;
        if (link.trackId.isNull())
        {
            int count = 0;
            std::set<int> ordinals;
            auto match = juce::Uuid::null();
            for (const auto& t : s.tracks)
                if (t.partner)
                {
                    ++count;
                    if (t.partner->nickname != peer.nickname) continue;
                    ordinals.insert (t.partner->ordinal);
                    match = t.id;
                }
            if (ordinals.size() == 1
                && std::none_of (next.begin(), next.end(), [&] (const auto& l) { return l.trackId == match; }))
                link.trackId = match;
            else
            {
                if (count >= Session::maxPartnerTracks) continue;
                int ordinal = 1;
                while (ordinals.count (ordinal)) ++ordinal;
                auto& t = s.tracks.emplace_back();
                t.channelId = juce::Uuid::null();
                t.hasChannel = false;
                t.partner = PartnerSource { peer.nickname, ordinal, peer.web };
                t.name = trackName (peer.nickname, ordinal == 1 ? 0 : ordinal);
                t.stereo = ! peer.web;
                link.trackId = t.id;
                changed = true;
            }
        }
        // The same unique nickname may return on a different client. Existing clips
        // keep their individual widths, as does a Capture already in progress.
        if (auto* t = s.findTrack (link.trackId); t && t->partner && t->partner->web != peer.web)
        {
            t->partner->web = peer.web;
            t->stereo = ! peer.web;
            changed = true;
        }
    }
    live = std::move (next);
    return changed;
}

namespace
{
bool writeUtf8Atomically (const juce::File& file, const juce::String& text)
{
    if (file == juce::File() || file.getParentDirectory().createDirectory().failed()) return false;
    juce::TemporaryFile temp (file);
    {
        auto out = temp.getFile().createOutputStream();
        if (! out || ! out->write (text.toRawUTF8(), text.getNumBytesAsUTF8())) return false;
        out->flush();
        if (out->getStatus().failed()) return false;
    }
    return temp.overwriteTargetFileWithTemporary();
}
}

juce::String getMarkerTimeline (const Session& s, std::optional<Frames> takeFrom)
{
    Frames first = takeFrom.value_or (maxFrame);
    for (const auto& track : s.tracks)
        if (! track.clips.empty()) first = std::min (first, track.clips.front().position);
    if (first == maxFrame) first = 0;

    juce::String text;
    for (const auto& m : s.markers)
    {
        const auto frames = std::max<Frames> (0, m.position - first);
        const auto seconds = static_cast<Frames> (static_cast<double> (frames) / s.sampleRate);
        if (seconds >= 3600) text << seconds / 3600 << ":";
        text << juce::String (seconds / 60 % 60).paddedLeft ('0', 2) << ":"
             << juce::String (seconds % 60).paddedLeft ('0', 2) << " : " << m.name << "\r\n";
    }
    return text;
}

juce::Result writeMarkerTimeline (const Session& s, const juce::File& file, std::optional<Frames> takeFrom)
{
    if (s.markers.empty()) return juce::Result::fail (tr ("추출할 마커가 없습니다."));
    if (! writeUtf8Atomically (file, getMarkerTimeline (s, takeFrom)))
        return juce::Result::fail (trf ("타임라인을 저장할 수 없습니다. {0}", file.getFullPathName()));
    return juce::Result::ok();
}

namespace SessionFile
{
namespace
{
using juce::var;
var object() { return var (new juce::DynamicObject()); }
var encode (const Session& s, const juce::File& folder)
{
    auto root = object();
    const bool partners = std::any_of (s.tracks.begin(), s.tracks.end(), [] (const auto& t) { return t.partner.has_value(); });
    root.getDynamicObject()->setProperty ("version", ! s.markers.empty() ? Session::version : (partners ? 3 : 2));
    root.getDynamicObject()->setProperty ("sampleRate", s.sampleRate);
    root.getDynamicObject()->setProperty ("rateEstablished", s.rateEstablished || s.length() > 0);
    root.getDynamicObject()->setProperty ("playhead", s.playhead);
    juce::Array<var> tracks;
    for (const auto& t : s.tracks)
    {
        auto row = object();
        auto& track = *row.getDynamicObject();
        track.setProperty ("id", t.id.toString());
        if (t.partner)
        {
            auto source = object();
            source.getDynamicObject()->setProperty ("nickname", t.partner->nickname);
            source.getDynamicObject()->setProperty ("ordinal", t.partner->ordinal);
            source.getDynamicObject()->setProperty ("kind", t.partner->web ? "web" : "native");
            track.setProperty ("partner", source);
        }
        else if (t.kind() == TrackKind::deviceInput)
            track.setProperty ("deviceInputFirst", t.deviceInputFirst);
        else
        {
            track.setProperty ("channelId", t.channelId.toString());
            track.setProperty ("hasChannel", t.hasChannel);
        }
        if (! t.partner) track.setProperty ("duplicateNumber", t.duplicateNumber);
        track.setProperty ("name", t.name);
        track.setProperty ("stereo", t.stereo);
        track.setProperty ("recArm", ! t.partner && t.recArm);
        track.setProperty ("solo", t.solo);
        track.setProperty ("mute", t.mute);
        track.setProperty ("height", t.height);
        juce::Array<var> clips;
        for (const auto& c : t.clips)
        {
            auto item = object();
            auto& clip = *item.getDynamicObject();
            clip.setProperty ("id", c.id.toString());
            clip.setProperty ("name", c.name);
            clip.setProperty ("file", c.file.isAChildOf (folder)
                ? c.file.getRelativePathFrom (folder).replaceCharacter ('\\', '/') : c.file.getFullPathName());
            clip.setProperty ("fileChannels", c.fileChannels);
            clip.setProperty ("fileLength", c.fileLength);
            clip.setProperty ("sourceStart", c.sourceStart);
            clip.setProperty ("length", c.length);
            clip.setProperty ("position", c.position);
            clip.setProperty ("fadeIn", c.fadeIn);
            clip.setProperty ("fadeOut", c.fadeOut);
            clips.add (item);
        }
        track.setProperty ("clips", clips);
        tracks.add (row);
    }
    root.getDynamicObject()->setProperty ("tracks", tracks);
    if (! s.markers.empty())
    {
        juce::Array<var> markers;
        for (const auto& m : s.markers)
        {
            auto item = object();
            item.getDynamicObject()->setProperty ("id", m.id.toString());
            item.getDynamicObject()->setProperty ("position", m.position);
            item.getDynamicObject()->setProperty ("name", m.name);
            markers.add (item);
        }
        root.getDynamicObject()->setProperty ("markers", markers);
    }
    return root;
}

bool integer (const var& value) { return value.isInt() || value.isInt64(); }
bool readId (const var& value, juce::Uuid& id)
{
    const auto str = value.toString();
    if (! value.isString() || str.length() != 32 || ! str.containsOnly ("0123456789abcdefABCDEF")) return false;
    id = juce::Uuid (str);
    return ! id.isNull();
}
bool readMarkers (const var& root, int version, Session& s)
{
    if (version < 4) return ! root.hasProperty ("markers");
    const auto* markers = root["markers"].getArray();
    if (! markers) return false;
    std::set<juce::Uuid> ids;
    for (const auto& item : *markers)
    {
        auto& m = s.markers.emplace_back();
        if (! readId (item["id"], m.id) || ! ids.insert (m.id).second
            || ! integer (item["position"]) || ! item["name"].isString()) return false;
        m.position = item["position"];
        if (m.position < 0) return false;
        m.name = markerName (item["name"].toString());
    }
    sortMarkers (s);
    return true;
}
bool readTrackInput (const var& row, int version, Track& t)
{
    if (row.hasProperty ("partner"))
    {
        const auto& source = row["partner"];
        if (version < 3 || row.hasProperty ("channelId") || row.hasProperty ("hasChannel")
            || row.hasProperty ("deviceInputFirst") || row.hasProperty ("duplicateNumber")
            || ! readId (row["id"], t.id) || ! source["nickname"].isString()
            || ! source["kind"].isString() || ! integer (source["ordinal"])) return false;
        const auto nickname = source["nickname"].toString().trim();
        const auto kind = source["kind"].toString();
        const juce::int64 ordinal = source["ordinal"];
        if (nickname.isEmpty() || ordinal < 1 || ordinal > Session::maxPartnerTracks
            || (kind != "native" && kind != "web") || t.stereo != (kind == "native")) return false;
        t.partner = PartnerSource { nickname, static_cast<int> (ordinal), kind == "web" };
        t.channelId = juce::Uuid::null();
        t.hasChannel = false;
        return true;
    }
    const bool legacy = version == 1;
    if (row.hasProperty ("deviceInputFirst"))
    {
        const auto& first = row["deviceInputFirst"];
        if (legacy || row.hasProperty ("channelId") || row.hasProperty ("hasChannel")
            || ! integer (first) || ! validDeviceInput (static_cast<juce::int64> (first), t.stereo)) return false;
        t.deviceInputFirst = static_cast<int> (first);
        t.channelId = juce::Uuid::null();
        t.hasChannel = false;
    }
    else
    {
        if (! readId (row["channelId"], t.channelId) || ! row["hasChannel"].isBool()) return false;
        t.hasChannel = row["hasChannel"];
    }
    if (legacy)
    {
        t.id = t.channelId;
        return true;
    }
    if (! readId (row["id"], t.id) || ! integer (row["duplicateNumber"])) return false;
    const juce::int64 number = row["duplicateNumber"];
    if (number != 0 && (number < 2 || number > Session::maxAddedTracks + 1)) return false;
    t.duplicateNumber = static_cast<int> (number);
    return t.kind() == TrackKind::deviceInput || (t.kind() == TrackKind::channel) == (number == 0);
}

bool decode (const var& root, const juce::File& folder, Session& s)
{
    if (! root["tracks"].isArray() || ! integer (root["playhead"]) || ! (integer (root["sampleRate"]) || root["sampleRate"].isDouble()))
        return false;
    s.sampleRate = root["sampleRate"];
    s.playhead = root["playhead"];
    if (! std::isfinite (s.sampleRate) || s.sampleRate <= 0 || s.playhead < 0) return false;
    if (root.hasProperty ("rateEstablished") && ! root["rateEstablished"].isBool()) return false;
    s.rateEstablished = root["rateEstablished"];
    const int version = root["version"];
    if (! readMarkers (root, version, s)) return false;
    std::set<juce::Uuid> trackIds, clipIds;
    std::set<std::pair<juce::String, int>> partnerNumbers;
    std::set<std::pair<juce::Uuid, int>> channelNumbers;
    std::set<std::tuple<int, bool, int>> deviceNumbers;
    int liveChannels = 0, added = 0;
    for (const auto& row : *root["tracks"].getArray())
    {
        auto& t = s.tracks.emplace_back();
        if (! row["name"].isString() || ! row["clips"].isArray())
            return false;
        for (const auto* key : { "stereo", "recArm", "solo", "mute" })
            if (! row[key].isBool()) return false;
        t.name = row["name"].toString();
        t.stereo = row["stereo"];
        if (! readTrackInput (row, version, t) || ! trackIds.insert (t.id).second) return false;
        if (t.partner)
        {
            if (! partnerNumbers.emplace (t.partner->nickname, t.partner->ordinal).second
                || partnerNumbers.size() > Session::maxPartnerTracks) return false;
        }
        else if (t.kind() == TrackKind::deviceInput)
        {
            if (! deviceNumbers.emplace (t.deviceInputFirst, t.stereo, t.duplicateNumber).second) return false;
        }
        else if (! channelNumbers.emplace (t.channelId, t.duplicateNumber).second) return false;
        t.recArm = ! t.partner && static_cast<bool> (row["recArm"]); t.solo = row["solo"]; t.mute = row["mute"];
        if (row.hasProperty ("height"))
        {
            if (! integer (row["height"])) return false;
            t.height = static_cast<int> (std::clamp<Frames> (row["height"], Track::minHeight, Track::maxHeight));
        }
        if (t.kind() == TrackKind::channelDuplicate || t.kind() == TrackKind::deviceInput)
        {
            if (++added > Session::maxAddedTracks) return false;
        }
        else if (t.hasChannel && ++liveChannels > MixSession::maxChannels) return false;
        Frames last = 0;
        for (const auto& item : *row["clips"].getArray())
        {
            auto& c = t.clips.emplace_back();
            if (! readId (item["id"], c.id) || ! clipIds.insert (c.id).second || ! item["name"].isString() || ! item["file"].isString())
                return false;
            for (const auto* key : { "fileChannels", "fileLength", "position", "length", "sourceStart", "fadeIn", "fadeOut" })
                if (! integer (item[key])) return false;
            const auto path = item["file"].toString();
            if (path.isEmpty()) return false;
            c.file = folder.getChildFile (path);
            c.name = item["name"].toString();
            const Frames width = item["fileChannels"];
            c.fileChannels = static_cast<int> (width);
            c.fileLength = item["fileLength"]; c.position = item["position"]; c.length = item["length"];
            c.sourceStart = item["sourceStart"]; c.fadeIn = item["fadeIn"]; c.fadeOut = item["fadeOut"];
            if ((width != 1 && width != 2) || c.position < last || c.length <= 0 || c.length > maxFrame - c.position
                || c.sourceStart < 0 || c.sourceStart > c.fileLength || c.length > c.fileLength - c.sourceStart
                || c.fadeIn < 0 || c.fadeIn > c.length || c.fadeOut < 0 || c.fadeOut > c.length - c.fadeIn)
                return false;
            last = c.end();
            s.rateEstablished = true;
        }
    }
    for (const auto& t : s.tracks)
        if (t.kind() == TrackKind::channelDuplicate && ! channelNumbers.count ({ t.channelId, 0 })) return false;
    return true;
}
const juce::String backupDirectory ("Session File Backups");
const juce::String stampFormat ("%Y-%m-%d_%H-%M-%S");

bool isBackupStamp (const juce::String& stamp)
{
    if (stamp.replaceCharacters ("123456789", "000000000") != "0000-00-00_00-00-00") return false;
    const int year = stamp.substring (0, 4).getIntValue(), month = stamp.substring (5, 7).getIntValue();
    const int day = stamp.substring (8, 10).getIntValue();
    const int days[] = { 31, (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 29 : 28,
                         31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return year > 0 && month >= 1 && month <= 12 && day >= 1 && day <= days[month - 1]
        && stamp.substring (11, 13).getIntValue() < 24 && stamp.substring (14, 16).getIntValue() < 60
        && stamp.substring (17).getIntValue() < 60;
}

juce::Result write (const var& root, const juce::File& file)
{
    if (writeUtf8Atomically (file, juce::JSON::toString (root))) return juce::Result::ok();
    return juce::Result::fail (trf ("레코딩 세션을 저장할 수 없습니다. {0}", file.getFullPathName()));
}
}

juce::Result save (const Session& s, const juce::File& file)
{
    return write (encode (s, file.getParentDirectory()), file);
}

juce::Result backup (const Session& s, const juce::File& file, juce::Time now)
{
    const auto folder = file.getParentDirectory();
    const auto backups = folder.getChildFile (backupDirectory);
    const auto prefix = file.getFileNameWithoutExtension() + ".bak.";
    auto root = encode (s, folder);
    root.getDynamicObject()->setProperty ("originalSessionFile", file.getFileName());
    const auto result = write (root, backups.getChildFile (prefix + now.formatted (stampFormat) + Session::fileExtension));
    if (result.failed()) return result;

    std::vector<juce::File> matching;
    for (const auto& entry : backups.findChildFiles (juce::File::findFiles, false, "*.lmrec"))
    {
        const auto name = entry.getFileNameWithoutExtension();
        if (name.startsWithIgnoreCase (prefix) && isBackupStamp (name.substring (prefix.length())))
            matching.push_back (entry);
    }
    std::sort (matching.begin(), matching.end(), [] (const auto& a, const auto& b) {
        return a.getFileName().compareIgnoreCase (b.getFileName()) > 0;
    });
    for (size_t i = 15; i < matching.size(); ++i)
        if (! matching[i].deleteFile())
            return juce::Result::fail (matching[i].getFullPathName());
    return result;
}

juce::Result load (const juce::File& file, Session& out, juce::File* sessionFile)
{
    const auto root = juce::JSON::parse (file);
    if (integer (root["version"]) && (static_cast<Frames> (root["version"]) < 1
        || static_cast<Frames> (root["version"]) > Session::version))
        return juce::Result::fail (tr ("지원하지 않는 레코딩 세션 버전입니다."));
    Session loaded;
    auto original = file;
    if (root.hasProperty ("originalSessionFile"))
    {
        const auto name = root["originalSessionFile"].toString();
        if (! file.getParentDirectory().getFileName().equalsIgnoreCase (backupDirectory)
            || ! name.endsWithIgnoreCase (Session::fileExtension) || name.containsAnyOf ("/\\:"))
            return juce::Result::fail (trf ("레코딩 세션을 읽을 수 없습니다. {0}", file.getFullPathName()));
        original = file.getParentDirectory().getParentDirectory().getChildFile (name);
    }
    if (! integer (root["version"]) || ! decode (root, original.getParentDirectory(), loaded))
        return juce::Result::fail (trf ("레코딩 세션을 읽을 수 없습니다. {0}", file.getFullPathName()));
    out = std::move (loaded);
    if (sessionFile) *sessionFile = original;
    return juce::Result::ok();
}
}
}
