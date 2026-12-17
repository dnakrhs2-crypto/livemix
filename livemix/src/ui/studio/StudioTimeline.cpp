#include "StudioTimeline.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gocue::livemix::studio
{
namespace
{
// down to single samples (gom 2026-12-10 "트랙 확대 더 크게"): 8 px a sample at 48 kHz
constexpr double minPixelsPerSecond = 0.05, maxPixelsPerSecond = 384000.0;
// frames a pixel below which the waveform comes from the samples, not the peaks: one peak spans more than a pixel
// there, and a click would stand as wide as its 256 frames (review 2026-12-10); below the second, a line through them
constexpr double sampleColumnsBelow = (double) PeakStore::framesPerPeak, sampleLineBelow = 4.0;
constexpr float wheelNotch = 0.46875f;   // JUCE's delta for one notch of a Windows mouse wheel (120 / 256)

// a region inside its 92 px lane (rec_window.html): 2 px down, 86 tall, a 1 px edge and a 1 px ring, the 16 px name
// row, then the 68 px waveform (one band, or L over R)
constexpr int clipTop = 2, labelHeight = 16, fadeTop = 18;
constexpr int regionHeight (const Track& track) { return track.height - 6; }
constexpr int takeTop = clipTop + labelHeight;   // a take as it records: no frame, its waveform 16 px down

// the smart tool's zones in a region (smart_tool.html, 1x): the top corners 14 x 20 fade, the ends below them 8 px trim,
// the rest of the top 43 px selects, the lower part grabs
constexpr int fadeCornerWidth = 14, fadeCornerHeight = 20, trimWidth = 8;

bool listed (const std::vector<juce::Uuid>& ids, const juce::Uuid& id)
{
    return std::find (ids.begin(), ids.end(), id) != ids.end();
}

/** A clip's waveform in one band: min / max per pixel column, filled like the mock's SVG path; 'gain' the window's
    waveform size (what reaches the band's edge is cut there). */
void fillWave (juce::Graphics& g, juce::Rectangle<int> band, int x0, const std::vector<float>& mins,
               const std::vector<float>& maxs, juce::Colour colour, float gain)
{
    const auto n = (int) juce::jmin (mins.size(), maxs.size());
    if (n <= 0)
        return;

    const float mid = (float) band.getY() + (float) band.getHeight() * 0.5f;
    const float half = (float) band.getHeight() * 0.5f * 0.94f;
    const auto y = [&] (int i, bool top)
    {
        const auto lo = mins[(size_t) i], hi = maxs[(size_t) i];
        if (hi < lo)
            return mid;   // a column with no samples
        const float upper = mid - juce::jlimit (-1.0f, 1.0f, hi * gain) * half;
        const float lower = mid - juce::jlimit (-1.0f, 1.0f, lo * gain) * half;
        // a value that holds over the column (a flat top, a clipped or enlarged peak at the band's edge) keeps a
        // 1 px line instead of an outline with nothing inside
        const float centre = (upper + lower) * 0.5f, reach = juce::jmax (0.5f, (lower - upper) * 0.5f);
        return top ? centre - reach : centre + reach;
    };

    juce::Path p;
    p.startNewSubPath ((float) x0, y (0, true));
    for (int i = 0; i < n; ++i)
        p.lineTo ((float) x0 + (float) i + 0.5f, y (i, true));
    p.lineTo ((float) (x0 + n), y (n - 1, true));
    p.lineTo ((float) (x0 + n), y (n - 1, false));
    for (int i = n; --i >= 0;)
        p.lineTo ((float) x0 + (float) i + 0.5f, y (i, false));
    p.lineTo ((float) x0, y (0, false));
    p.closeSubPath();

    g.setColour (colour);
    g.fillPath (p);
}

/** A take as it records: the mock's bars, one every 2 px, blend into one even shape at half strength. */
void fillTake (juce::Graphics& g, juce::Rectangle<int> band, int x0, int n, const std::vector<float>& mins,
               const std::vector<float>& maxs, float gain)
{
    n = juce::jmin (n, (int) mins.size(), (int) maxs.size());
    if (n <= 0)
        return;

    const float mid = (float) band.getY() + (float) band.getHeight() * 0.5f;
    const float reach = (float) band.getHeight() * 0.45f;
    const auto a = [&] (int i)
    {
        const auto lo = mins[(size_t) i], hi = maxs[(size_t) i];
        return hi < lo ? 0.0f : juce::jmin (1.0f, juce::jmax (std::abs (lo), std::abs (hi)) * gain) * reach;
    };

    juce::Path p;
    p.startNewSubPath ((float) x0, mid - a (0));
    for (int i = 0; i < n; ++i)
        p.lineTo ((float) x0 + (float) i + 0.5f, mid - a (i));
    p.lineTo ((float) (x0 + n), mid - a (n - 1));
    p.lineTo ((float) (x0 + n), mid + a (n - 1));
    for (int i = n; --i >= 0;)
        p.lineTo ((float) x0 + (float) i + 0.5f, mid + a (i));
    p.lineTo ((float) x0, mid + a (0));
    p.closeSubPath();

    g.setColour (look::liveBar.withAlpha (0.5f));
    g.fillPath (p);
}
} // namespace

//==============================================================================
StudioTimeline::StudioTimeline (StudioController& c, StudioEngine& e)
    : controller (c), engine (e),
      caret (look::icon::path (look::icon::caretDown)),
      // Tabler Icons 3.48.0 (MIT): cursor-text, hand-grab, brackets-contain-start / -end, ease-out (the mock's 5th sheet)
      selectCursor (look::makeCursor ({ "M10 12h4", "M9 4a3 3 0 0 1 3 3v10a3 3 0 0 1 -3 3",
                                        "M15 4a3 3 0 0 0 -3 3v10a3 3 0 0 0 3 3" }, { 12, 12 })),
      grabCursor (look::makeCursor ({ "M8 11v-3.5a1.5 1.5 0 0 1 3 0v2.5", "M11 9.5v-3a1.5 1.5 0 0 1 3 0v3.5",
                                      "M14 7.5a1.5 1.5 0 0 1 3 0v2.5",
                                      "M17 9.5a1.5 1.5 0 0 1 3 0v4.5a6 6 0 0 1 -6 6h-2h.208a6 6 0 0 1 -5.012 -2.7l-.196 -.3"
                                      "c-.312 -.479 -1.407 -2.388 -3.286 -5.728a1.5 1.5 0 0 1 .536 -2.022a1.867 1.867 0 0 1 "
                                      "2.28 .28l1.47 1.47" }, { 12, 12 })),
      trimStartCursor (look::makeCursor ({ "M9 4h-4v16h4", "M18 16h-.01", "M14 16h-.01", "M10 16h-.01" }, { 5, 12 })),
      trimEndCursor (look::makeCursor ({ "M14 4h4v16h-4", "M5 16h.01", "M9 16h.01", "M13 16h.01" }, { 18, 12 })),
      fadeInCursor (look::makeCursor ({ "M3 20s10 -16 18 -16" }, { 12, 12 })),
      fadeOutCursor (look::makeCursor ({ "M3 20s10 -16 18 -16" }, { 12, 12 }, true)),
      heightCursor (look::heightCursor())
{
    setOpaque (true);
    setComponentID ("studio-timeline");

    // a marker's name in place: the band's font on a dark field, framed by the timeline in the markers' blue
    nameEditor.setComponentID ("studio-marker-name");
    nameEditor.setTitle (tr ("마커 이름"));
    nameEditor.setFont (look::words (11.0f));
    nameEditor.setJustification (juce::Justification::centredLeft);
    nameEditor.setIndents (4, 0);
    nameEditor.setBorder ({});
    nameEditor.setInputRestrictions (100);   // the model's longest name
    nameEditor.setColour (juce::TextEditor::backgroundColourId, look::markerField);
    nameEditor.setColour (juce::TextEditor::textColourId, look::markerText);
    nameEditor.setColour (juce::TextEditor::highlightColourId, look::markerHead.withAlpha (0.6f));
    nameEditor.setColour (juce::TextEditor::highlightedTextColourId, look::markerText);
    nameEditor.setColour (juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
    nameEditor.setColour (juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
    nameEditor.setColour (juce::CaretComponent::caretColourId, look::markerText);
    nameEditor.onReturnKey = [this] { endMarkerName (true); };
    nameEditor.onEscapeKey = [this] { endMarkerName (false); };
    nameEditor.onFocusLost = [this]   // a click elsewhere keeps what was typed (a late word of a loss is not one)
    {
        if (! nameEditor.hasKeyboardFocus (true))
            endMarkerName (true);
    };
    addChildComponent (nameEditor);
}

StudioTimeline::~StudioTimeline()
{
    if (clickWindow != nullptr)
        clickWindow->removeMouseListener (&clickAway);
}

//==============================================================================
double StudioTimeline::rate() const noexcept
{
    return juce::jmax (1.0, controller.getSession().sampleRate);
}

double StudioTimeline::xOf (Frames f) const noexcept
{
    return ((double) f / rate() - start) * pps;
}

int StudioTimeline::xi (Frames f) const noexcept
{
    return (int) juce::jlimit (-4.0e6, 4.0e6, std::floor (xOf (f) + 0.5));   // within JUCE's 24.8 fixed point
}

Frames StudioTimeline::frameAt (double x) const noexcept
{
    return (Frames) std::llround ((start + x / pps) * rate());
}

Frames StudioTimeline::framesPerPixel() const noexcept
{
    return juce::jmax<Frames> (1, (Frames) std::ceil (rate() / pps));
}

int StudioTimeline::laneTop (int row) const noexcept
{
    int y = look::topHeight - scrollY;
    const auto& tracks = controller.getSession().tracks;
    for (int i = 0; i < row && i < static_cast<int> (tracks.size()); ++i)
        y += tracks[static_cast<size_t> (i)].height;
    return y;
}

int StudioTimeline::rowAt (int y) const noexcept
{
    if (y < look::topHeight)
        return -1;
    const int row = rowFor (y);
    return y < laneTop (row + 1) ? row : -1;
}

int StudioTimeline::rowFor (int y) const noexcept
{
    const auto& tracks = controller.getSession().tracks;
    int top = look::topHeight - scrollY;
    for (int row = 0; row < static_cast<int> (tracks.size()); ++row)
    {
        top += tracks[static_cast<size_t> (row)].height;
        if (y < top) return row;
    }
    return static_cast<int> (tracks.size()) - 1;
}

int StudioTimeline::rowOf (const juce::Uuid& trackId) const noexcept
{
    const auto& tracks = controller.getSession().tracks;
    for (size_t i = 0; i < tracks.size(); ++i)
        if (tracks[i].id == trackId)
            return (int) i;
    return -1;
}

int StudioTimeline::playheadX() const
{
    return xi (controller.getPlayhead());
}

//==============================================================================
double StudioTimeline::visibleSeconds() const
{
    return (double) juce::jmax (1, getWidth()) / pps;
}

double StudioTimeline::contentSeconds() const
{
    // the playhead runs with a take as it records; a marker past the audio (its take undone, its region cut) stays in
    // reach
    const auto& session = controller.getSession();
    auto end = juce::jmax (session.length(), controller.getPlayhead());
    for (const auto& m : session.markers)
        end = juce::jmax (end, m.position);
    return (double) end / rate() + visibleSeconds();
}

int StudioTimeline::lanesHeight() const
{
    return juce::jmax (0, getHeight() - look::topHeight);
}

int StudioTimeline::contentHeight() const
{
    return laneTop (static_cast<int> (controller.getSession().tracks.size())) - laneTop (0);
}

bool StudioTimeline::clampView()
{
    const auto s = juce::jlimit (0.0, juce::jmax (0.0, contentSeconds() - visibleSeconds()), start);
    const auto y = juce::jlimit (0, juce::jmax (0, contentHeight() - lanesHeight()), scrollY);
    const bool changed = s != start || y != scrollY;
    start = s;
    scrollY = y;
    return changed;
}

void StudioTimeline::viewChanged()
{
    placeNameEditor();
    repaint();
    if (onViewChanged)
        onViewChanged();
}

void StudioTimeline::setStart (double seconds)
{
    seconds = juce::jlimit (0.0, juce::jmax (0.0, contentSeconds() - visibleSeconds()), seconds);
    if (seconds != start)
    {
        start = seconds;
        viewChanged();
    }
}

void StudioTimeline::setScrollY (int y)
{
    y = juce::jlimit (0, juce::jmax (0, contentHeight() - lanesHeight()), y);
    if (y != scrollY)
    {
        scrollY = y;
        viewChanged();
    }
}

void StudioTimeline::zoom (double factor, std::optional<float> aboutX)
{
    const auto next = juce::jlimit (minPixelsPerSecond, maxPixelsPerSecond, pps * factor);
    if (next == pps)
        return;

    double anchor = getWidth() * 0.5;
    if (aboutX)
        anchor = *aboutX;
    else if (const auto x = xOf (controller.getPlayhead()); x >= 0.0 && x <= (double) getWidth())
        anchor = x;

    const auto seconds = start + anchor / pps;
    pps = next;
    start = seconds - anchor / pps;
    clampView();
    viewChanged();
}

void StudioTimeline::contentChanged()
{
    const auto& session = controller.getSession();
    if (! drag.track.isNull() && ! session.findTrack (drag.track)) drag = {};
    if (! heightHandle.isNull() && ! session.findTrack (heightHandle)) setHeightHandle (-1);

    // a marker gone meanwhile (an undo, another session): its drag and its name in place go with it
    const auto exists = [&session] (const juce::Uuid& id)
    {
        return std::any_of (session.markers.begin(), session.markers.end(), [&id] (const Marker& m) { return m.id == id; });
    };
    if (! drag.marker.isNull() && ! exists (drag.marker))
    {
        drag = {};
        markerPreview.reset();
        markerOff = false;
    }
    if (naming && ! namedMarker.isNull() && ! exists (namedMarker))
        endMarkerName (false);

    clampView();
    viewChanged();
}

void StudioTimeline::revealPlayhead()
{
    const auto x = xOf (controller.getPlayhead());
    if (x < 0.0 || x > (double) getWidth() - 1.0)
        setStart ((double) controller.getPlayhead() / rate() - visibleSeconds() * 0.1);
}

void StudioTimeline::scaleWaves (bool bigger)
{
    const int next = juce::jlimit (1, maxWaveScale, bigger ? waveScale * 2 : waveScale / 2);
    if (next == waveScale)
        return;
    waveScale = next;
    repaint();
}

int StudioTimeline::heightRowAt (int y) const noexcept
{
    // the gap between two rows of regions: a region ends 4 px above its lane's bottom, the next starts 2 px below it
    if (y < look::topHeight || y >= getHeight())
        return -1;
    const auto& tracks = controller.getSession().tracks;
    int bottom = look::topHeight - scrollY;
    for (int row = 0; row < (int) tracks.size(); ++row)
    {
        bottom += tracks[(size_t) row].height;
        if (y < bottom - 4)
            return -1;
        if (y < bottom + 2)
            return row;
    }
    return -1;
}

void StudioTimeline::setHeightHandle (int row)
{
    const auto id = row < 0 ? juce::Uuid::null() : controller.getSession().tracks[(size_t) row].id;
    if (id == heightHandle)
        return;
    const auto edge = [this] (int r) { return juce::Rectangle<int> (0, laneTop (r + 1) - 2, getWidth(), 2); };
    if (const int previous = getHeightHandle(); previous >= 0)
        repaint (edge (previous));
    heightHandle = id;
    if (row >= 0)
        repaint (edge (row));
    if (onHeightHandleChanged)
        onHeightHandleChanged();
}

void StudioTimeline::resized()
{
    clampView();
    viewChanged();
}

//==============================================================================
void StudioTimeline::tick (bool peaksChanged)
{
    const bool playing = controller.isPlaying(), recording = controller.isRecording();
    const auto now = juce::Time::getMillisecondCounter();

    // Keep the drag anchor in the same view (a region or a marker held). Dragging past an edge still scrolls in
    // mouseDrag().
    const bool editing = drag.gesture || drag.zone == Zone::lane || drag.zone == Zone::select || drag.zone == Zone::marker;
    if (playing && ! editing)
    {
        // Pro Tools' page scrolling: past the right edge (or out of sight when playing starts) the view jumps on
        const auto head = controller.getPlayhead();
        const auto x = xOf (head);
        if (x < 0.0 || x >= (double) getWidth() - 1.0)
            setStart ((double) head / rate());
    }
    else if (! editing && wasPlaying)
    {
        revealPlayhead();   // stopped: the playhead went back to where playing started, or on to a take's end
    }

    if (recording)
    {
        // the takes grow together: repaint their new end (and the last half second, whose peaks may come late)
        Frames from = -1, to = -1;
        for (const auto& take : engine.takesInProgress())
        {
            from = take.second.position;
            to = juce::jmax (to, take.second.end());
        }

        if (to >= 0)
        {
            const auto since = juce::jmax (from, (lastTakeEnd < 0 ? from : juce::jmin (lastTakeEnd, to)) - (Frames) (rate() * 0.5));
            const int x0 = xi (since) - 1, x1 = xi (to) + 2;
            if (x1 > 0 && x0 < getWidth())
                repaint (juce::Rectangle<int> (x0, look::topHeight, x1 - x0, lanesHeight()));
            lastTakeEnd = to;
        }

        // other files' peaks read meanwhile (a session opened just before): now and then, not 30 times a second
        if (peaksChanged && now - lastFullRepaint >= 1000)
        {
            repaint();
            lastFullRepaint = now;
        }
    }
    else
    {
        lastTakeEnd = -1;
        if (peaksChanged || wasRecording)
        {
            repaint();
            lastFullRepaint = now;
        }
    }

    if (recording != wasRecording)
    {
        // a take started or ended: a region drag in hand ends (record() closed its undo step), and the pointer shows
        // what a click does now - over a region only the selector while a take runs
        if (recording && drag.gesture)
            drag = {};
        if (isMouseOver())
            setMouseCursor (cursorFor (zoneAt (getMouseXYRelative()).zone));
    }

    repaintPlayhead (playheadX());
    if (! editing) wasPlaying = playing;   // defer a stop's reveal until mouse-up too
    wasRecording = recording;
}

void StudioTimeline::repaintPlayhead (int x)
{
    if (x == lastPlayheadX)
        return;
    repaint (lastPlayheadX - 6, 0, 13, getHeight());
    repaint (x - 6, 0, 13, getHeight());
    lastPlayheadX = x;
}

//==============================================================================
void StudioTimeline::paint (juce::Graphics& g)
{
    using namespace look;
    const auto area = g.getClipBounds();

    if (area.getY() < rulerHeight)
        paintRuler (g, area);
    if (area.getY() < topHeight && area.getBottom() > rulerHeight)
        paintMarkers (g, area);

    const juce::Rectangle<int> lanes (0, topHeight, getWidth(), lanesHeight());
    if (const auto inLanes = area.getIntersection (lanes); ! inLanes.isEmpty())
    {
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (lanes);
        g.setColour (laneFace);
        g.fillRect (inLanes);

        std::vector<std::pair<juce::Uuid, Clip>> takes;
        if (controller.isRecording())
            takes = engine.takesInProgress();

        const auto& tracks = controller.getSession().tracks;
        for (int row = juce::jmax (0, rowFor (inLanes.getY())); row < (int) tracks.size() && laneTop (row) < inLanes.getBottom(); ++row)
        {
            const Clip* take = nullptr;
            for (const auto& t : takes)
                if (t.first == tracks[(size_t) row].id)
                    take = &t.second;
            paintLane (g, tracks[(size_t) row], row, inLanes, take);
        }
    }

    paintMarkerLines (g, area);
    paintRange (g, area);
    paintPlayhead (g);
}

void StudioTimeline::paintRuler (juce::Graphics& g, juce::Rectangle<int> area)
{
    using namespace look;
    const int w = getWidth();
    g.setColour (rulerFace);
    g.fillRect (0, 0, w, rulerHeight - 1);
    g.setColour (rulerEdge);
    g.fillRect (0, rulerHeight - 1, w, 1);

    // a labelled tick every majorStep, a short one half way
    const double major = majorStep (pps), minor = major * 0.5;
    g.setFont (latin (10.0f));
    for (auto k = juce::jmax<juce::int64> (0, (juce::int64) std::floor ((start - 100.0 / pps) / minor));; ++k)
    {
        const int x = (int) std::floor (((double) k * minor - start) * pps + 0.5);
        if (x >= juce::jmin (w, area.getRight()))
            break;

        if (k % 2 == 0)
        {
            g.setColour (rulerTick);
            g.fillRect (x, 0, 1, rulerHeight - 1);
            // only whole labels: one cut at either edge reads as another time ('0:12' as '12')
            const auto label = timeText ((double) k * minor);
            if (x + 6 >= 0 && x + 6 + juce::GlyphArrangement::getStringWidthInt (g.getCurrentFont(), label) <= w)
            {
                g.setColour (rulerText);
                g.drawText (label, x + 6, 0, 90, rulerHeight - 1, juce::Justification::centredLeft, false);
            }
        }
        else
        {
            g.setColour (rulerTick);
            g.fillRect (x, rulerHeight - 6, 1, 5);
        }
    }
}

/** One marker as DVW draws it (MarkerPaint.h): the diamond's middle on the marker's exact time, a band from just past
    it to just before the next marker ('next', past the lane's end for the last), the name at the band's start - at the
    lane's left edge while the band comes on from before the view, as a region's name does - cut with '…' at the band's
    end or at 'textStop' (the view's end, the name field in front); none where not even its first letter and the '…'
    fit. 'alpha' below 1: dragged off the lane, it goes when the mouse comes up. */
static void paintMarkerFlag (juce::Graphics& g, float x, float next, int top, int height, const juce::String& name,
                             const juce::Font& font, float alpha, float textStop = std::numeric_limits<float>::max())
{
    using namespace look;
    const float y = (float) top + (float) height * 0.5f;
    const float band = juce::jmax (0.0f, next - 5.0f - (x + 4.0f));
    g.setColour (markerBand.withMultipliedAlpha (alpha));
    g.fillRect (x + 4.0f, (float) top + 1.0f, band, (float) height - 2.0f);

    juce::Path diamond;
    diamond.startNewSubPath (x, y - 5.0f);
    diamond.lineTo (x + 4.0f, y);
    diamond.lineTo (x, y + 5.0f);
    diamond.lineTo (x - 4.0f, y);
    diamond.closeSubPath();
    g.setColour (markerHeadEdge.withMultipliedAlpha (alpha));
    g.strokePath (diamond, juce::PathStrokeType (1.5f));
    g.setColour (markerHead.withMultipliedAlpha (alpha));
    g.fillPath (diamond);

    if (name.isEmpty())
        return;
    const float left = juce::jmax (x + 7.0f, 4.0f), room = juce::jmin (x + band - 1.0f, textStop) - left;
    const float whole = std::ceil (juce::GlyphArrangement::getStringWidth (font, name)) + 2.0f;
    const auto start = name.substring (0, 1) + juce::String::charToString ((juce::juce_wchar) 0x2026);   // '가…'
    const float least = juce::jmin (whole, std::ceil (juce::GlyphArrangement::getStringWidth (font, start)) + 2.0f);
    if (room < least)
        return;
    g.setColour (markerText.withMultipliedAlpha (alpha));
    g.setFont (font);
    g.drawText (name, juce::Rectangle<float> (left, (float) top, juce::jmin (room, whole), (float) height), juce::Justification::centredLeft, true);
}

std::vector<StudioTimeline::ShownMarker> StudioTimeline::shownMarkers() const
{
    std::vector<ShownMarker> shown;
    for (const auto& m : controller.getSession().markers)
    {
        if (naming && m.id == namedMarker)
            shown.push_back ({ m.id, m.position, {}, false });   // its name is in the editor over its band
        else if (m.id == drag.marker && markerPreview)
            shown.push_back ({ m.id, *markerPreview, m.name, markerOff });
        else
            shown.push_back ({ m.id, m.position, m.name, false });
    }
    if (naming && namedMarker.isNull())
        shown.push_back ({ juce::Uuid::null(), namedAt, {}, false });   // a new one, named before it is made
    std::stable_sort (shown.begin(), shown.end(), [] (const ShownMarker& a, const ShownMarker& b) { return a.position < b.position; });
    return shown;
}

void StudioTimeline::paintMarkers (juce::Graphics& g, juce::Rectangle<int> area)
{
    using namespace look;
    const int w = getWidth(), height = markerHeight - 1;
    g.setColour (markerLane);
    g.fillRect (0, rulerHeight, w, height);
    g.setColour (markerLaneEdge);
    g.fillRect (0, topHeight - 1, w, 1);

    const auto shown = shownMarkers();
    // a name being typed covers its neighbours: one under the field shows no name (no end of it past the field), one
    // before it has its name cut where the field begins
    const auto field = naming ? nameField().toFloat() : juce::Rectangle<float>();
    {
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (0, rulerHeight, w, height);
        const auto font = words (11.0f);
        for (size_t i = 0; i < shown.size(); ++i)
        {
            const auto& m = shown[i];
            if (m.off)
                continue;   // drawn last, over the others
            const auto x = (float) xOf (m.position);
            auto next = (float) w + 5.0f;
            for (size_t j = i + 1; j < shown.size(); ++j)
                if (! shown[j].off) { next = (float) xOf (shown[j].position); break; }
            if (next < (float) area.getX() || x - 6.0f > (float) area.getRight())
                continue;
            auto textStop = (float) w - 2.0f;   // a name running on past the view ends in '…' at its edge
            if (naming && x + 4.0f >= field.getX())
                textStop = x <= field.getRight() ? 0.0f : textStop;
            else if (naming)
                textStop = juce::jmin (textStop, field.getX() - 4.0f);
            paintMarkerFlag (g, x, next, rulerHeight, height, m.name, font, 1.0f, textStop);
        }
        for (const auto& m : shown)
            if (m.off)
                paintMarkerFlag (g, (float) xOf (m.position), (float) xOf (m.position) + 140.0f, rulerHeight, height, m.name, font, 0.35f);
    }

    if (naming)
    {
        g.setColour (markerHead);   // the name being typed: framed in the markers' blue
        g.drawRect (nameField(), 1);
    }
}

void StudioTimeline::paintMarkerLines (juce::Graphics& g, juce::Rectangle<int> area)
{
    using namespace look;
    // DVW's paintMarkerLine: the marker's own colour, 1 px, down the lanes
    for (const auto& m : shownMarkers())
    {
        const int x = xi (m.position);
        if (x < area.getX() - 1 || x > area.getRight())
            continue;
        g.setColour (m.off ? markerHead.withAlpha (0.35f) : markerHead);
        g.fillRect (x, topHeight, 1, juce::jmax (0, getHeight() - topHeight));
    }
}

void StudioTimeline::repaintMarkers()
{
    repaint();   // the lane and the lines through every track
}

//==============================================================================
juce::Uuid StudioTimeline::markerAt (juce::Point<int> p) const
{
    if (p.y < look::rulerHeight || p.y >= look::topHeight)
        return juce::Uuid::null();
    const auto& markers = controller.getSession().markers;
    // the diamond nearest the press (the later, drawn on top, where two are as near); then the band to the next marker
    const Marker* nearest = nullptr;
    double best = 5.0;
    for (const auto& m : markers)
        if (const auto d = std::abs ((double) p.x - xOf (m.position)); d <= best)
        {
            best = d;
            nearest = &m;
        }
    if (nearest != nullptr)
        return nearest->id;
    for (size_t i = 0; i < markers.size(); ++i)
    {
        const auto x = xOf (markers[i].position);
        const auto next = i + 1 < markers.size() ? xOf (markers[i + 1].position) : (double) getWidth() + 5.0;
        if ((double) p.x >= x + 4.0 && (double) p.x < next - 5.0)
            return markers[i].id;
    }
    return juce::Uuid::null();
}

bool StudioTimeline::markerDraggedOff (juce::Point<float> p) const
{
    // DVW's rule: dragged up or down off the marker lane, past a little slack, the marker goes when let go
    constexpr float slack = 12.0f;
    return p.y < (float) look::rulerHeight - slack || p.y >= (float) look::topHeight + slack;
}

void StudioTimeline::addMarker()
{
    finishMarkerName();
    if (controller.isPlaying() || controller.isRecording())
    {
        controller.addMarkerAtPlayhead();   // 마커 N where it is heard, at once: the take or the playback goes on
        return;
    }
    revealPlayhead();
    // one already where the playhead stands (+ pressed twice): that one is named, not a second one hidden under it
    const auto at = controller.getPlayhead();
    for (const auto& m : controller.getSession().markers)
        if (m.position == at)
        {
            beginMarkerName (m.id, m.position, m.name);
            return;
        }
    beginMarkerName (juce::Uuid::null(), at, Edit::defaultMarkerName (controller.getSession()));
}

juce::String StudioTimeline::getTooltip()
{
    return markerTipAt (getMouseXYRelative());
}

juce::String StudioTimeline::markerTipAt (juce::Point<int> p) const
{
    if (naming || ! drag.marker.isNull())
        return {};
    const auto id = markerAt (p);
    for (const auto& m : controller.getSession().markers)
        if (m.id == id)
            return m.name;
    return {};
}

void StudioTimeline::renameMarker (const juce::Uuid& id)
{
    finishMarkerName();   // first: keeping a name puts new markers in place of the ones read below
    for (const auto& m : controller.getSession().markers)
        if (m.id == id)
        {
            beginMarkerName (id, m.position, m.name);
            return;
        }
}

void StudioTimeline::finishMarkerName()
{
    if (naming)
        endMarkerName (true);
}

void StudioTimeline::finishMarkerNameOnClicksIn (juce::Component& window)
{
    if (clickWindow != nullptr)
        clickWindow->removeMouseListener (&clickAway);
    clickWindow = &window;
    window.addMouseListener (&clickAway, true);
}

void StudioTimeline::ClickAway::mouseDown (const juce::MouseEvent& e)
{
    // a press in the field is the field's; anywhere else (a button, the headers, the menu bar) keeps the name first
    auto& field = timeline.nameEditor;
    if (e.eventComponent != &field && ! field.isParentOf (e.eventComponent))
        timeline.finishMarkerName();
}

void StudioTimeline::showMarkerMenu (const juce::Uuid& id, juce::Point<int> screenPosition)
{
    juce::PopupMenu menu;
    menu.addItem (1, tr ("이름 바꾸기"));
    menu.addItem (2, tr ("삭제"));
    juce::Component::SafePointer<StudioTimeline> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea ({ screenPosition.x, screenPosition.y, 1, 1 })
                                                .withDeletionCheck (*this),
                        [safe, id] (int chosen)
    {
        if (safe == nullptr)
            return;
        if (chosen == 1)
            safe->renameMarker (id);
        else if (chosen == 2)
            safe->controller.removeMarker (id);
    });
}

juce::Rectangle<int> StudioTimeline::nameField() const
{
    // over the band from the diamond's right tip, as wide as the name up to half the lane (a longer one scrolls inside
    // it); with no room for it before the view's end, up to the diamond's left tip instead. Either way the diamond
    // stays in sight, and the field keeps its side while the name grows.
    constexpr int least = 160;
    const int w = getWidth(), x = xi (namedAt), top = look::rulerHeight, height = look::markerHeight - 1;
    const int textWidth = juce::GlyphArrangement::getStringWidthInt (look::words (11.0f), nameEditor.getText());
    const int wanted = juce::jlimit (least, juce::jmax (least, w / 2), textWidth + 28);
    if (x + 4 >= 0 && x + 4 + least <= w)
        return { x + 4, top, juce::jmin (wanted, w - (x + 4)), height };
    if (x - 4 - least >= 0 && x - 4 <= w)
    {
        const int width = juce::jmin (wanted, x - 4);
        return { x - 4 - width, top, width, height };
    }
    // the diamond out of the view (playback paged on while it was named), or a lane too narrow: inside the view
    const int width = juce::jmin (wanted, w);
    return { juce::jlimit (0, juce::jmax (0, w - width), x + 4), top, width, height };
}

void StudioTimeline::placeNameEditor()
{
    if (naming)
        nameEditor.setBounds (nameField().reduced (1));
}

void StudioTimeline::beginMarkerName (const juce::Uuid& id, Frames at, const juce::String& text)
{
    naming = true;
    namedMarker = id;
    namedAt = juce::jmax<Frames> (0, at);
    nameEditor.setText (text, false);
    placeNameEditor();
    nameEditor.setVisible (true);
    nameEditor.grabKeyboardFocus();
    nameEditor.selectAll();
    nameEditor.onTextChange = [this] { placeNameEditor(); repaintMarkers(); };   // the field grows with the name
    repaintMarkers();
}

void StudioTimeline::endMarkerName (bool keep)
{
    if (! naming)
        return;
    naming = false;   // first: hiding the editor loses its focus, which comes back here
    nameEditor.onTextChange = nullptr;
    const auto text = nameEditor.getText();
    const auto id = namedMarker;
    const auto at = namedAt;
    nameEditor.setVisible (false);   // with the focus: it goes back to the window (its keys, its IME off)
    repaintMarkers();

    if (! keep)
        return;
    if (id.isNull())
        controller.addMarker (at, text);   // an empty name: 마커 N
    else if (text.trim().isNotEmpty())
        controller.renameMarker (id, text);
}

void StudioTimeline::paintLane (juce::Graphics& g, const Track& track, int row, juce::Rectangle<int> area, const Clip* take)
{
    using namespace look;
    const int y = laneTop (row);
    const int laneHeight = track.height, clipHeight = regionHeight (track);

    // the grid: the ruler's ticks, fainter at the unlabelled ones (none at zero, the lanes' left edge)
    const double major = majorStep (pps), minor = major * 0.5;
    for (auto k = juce::jmax<juce::int64> (1, (juce::int64) std::floor ((start + area.getX() / pps) / minor));; ++k)
    {
        const int x = (int) std::floor (((double) k * minor - start) * pps + 0.5);
        if (x >= area.getRight())
            break;
        if (x < area.getX())
            continue;
        g.setColour (k % 2 == 0 ? gridMajor : gridMinor);
        g.fillRect (x, y, 1, laneHeight - 2);
    }

    g.setColour (track.id == heightHandle ? rangeEdge : columnEdge);   // lit while the mouse is on it for the track's height
    g.fillRect (area.getX(), y + laneHeight - 2, area.getWidth(), 2);

    const auto& selection = controller.getSelection();
    const bool selectedRow = selection.isRange() && listed (selection.tracks, track.id);

    for (const auto& c : track.clips)
    {
        const int x0 = xi (c.position), x1 = juce::jmax (x0 + 1, xi (c.end()));
        if (x1 <= area.getX() || x0 >= area.getRight())
            continue;

        paintRegion (g, c, c.position, c.end(), y, clipHeight, region, true, area);

        if (selectedRow && selection.start < c.end() && selection.end > c.position)   // named: the name stays on it
            paintRegion (g, c, juce::jmax (selection.start, c.position), juce::jmin (selection.end, c.end()), y, clipHeight, selected, true, area);

        if (c.fadeIn > 0)
            paintFade (g, xOf (c.position), xOf (c.position + c.fadeIn), y, clipHeight, true);
        if (c.fadeOut > 0)
            paintFade (g, xOf (c.end() - c.fadeOut), xOf (c.end()), y, clipHeight, false);
    }

    if (take != nullptr)
        paintTake (g, *take, y, clipHeight, area);
}

void StudioTimeline::paintRegion (juce::Graphics& g, const Clip& c, Frames from, Frames to, int laneY, int clipHeight,
                                  const look::RegionLook& style, bool named, juce::Rectangle<int> area)
{
    using namespace look;
    const int x0 = xi (from), x1 = juce::jmax (x0 + 1, xi (to));
    const juce::Rectangle<int> box (x0, laneY + clipTop, x1 - x0, clipHeight);
    if (! box.intersects (area))
        return;

    const auto inner = box.reduced (1);
    const auto label = inner.withHeight (labelHeight);
    const auto body = inner.withTrimmedTop (labelHeight);
    const int bodyHeight = body.getHeight();

    g.setColour (style.fill);
    g.fillRect (box);
    g.setColour (style.labelFill);
    g.fillRect (label);

    // a faint line at each labelled time inside the region, under the waveform
    const double major = majorStep (pps);
    g.setColour (style.grid);
    for (auto k = juce::jmax ((juce::int64) std::ceil ((double) from / rate() / major),
                              (juce::int64) std::floor ((start + area.getX() / pps) / major));; ++k)
    {
        const int x = (int) std::floor (((double) k * major - start) * pps + 0.5);
        if (x >= juce::jmin (inner.getRight() - 1, area.getRight()))
            break;
        if (x > inner.getX() && x >= area.getX())
            g.fillRect (x, body.getY(), 1, body.getHeight());
    }

    // the waveform of the part in view: one band, or L over R
    const int bands = c.fileChannels == 2 ? 2 : 1;
    const int cx0 = juce::jmax (body.getX(), area.getX()), cx1 = juce::jmin (body.getRight(), area.getRight());
    const auto f0 = juce::jlimit (from, to, frameAt (cx0)), f1 = juce::jlimit (from, to, frameAt (cx1));

    for (int k = 0; k < bands; ++k)
    {
        const auto band = bands == 1 ? body
                        : k == 0 ? body.withHeight (bodyHeight / 2)
                                 : body.withTrimmedTop (bodyHeight / 2);

        const double perPixel = rate() / pps;
        if (cx1 > cx0 && f1 > f0)
        {
            if (perPixel < sampleLineBelow)
                paintSampleLine (g, band, c, from, to, cx0, cx1, k, style.wave);
            else if (perPixel < sampleColumnsBelow ? sampleColumns (c, f0, f1, cx1 - cx0, k)
                     : engine.getPeaks().get (c.file, c.sourceStart + (f0 - c.position), f1 - f0, cx1 - cx0, k, mins, maxs))
                fillWave (g, band, cx0, mins, maxs, style.wave, (float) waveScale);
        }

        if (cx1 > cx0)
        {
            const float mid = (float) band.getY() + (float) band.getHeight() * 0.5f;
            g.setColour (style.wave.withAlpha (0.6f));
            g.fillRect (juce::Rectangle<float> ((float) cx0, mid - 0.3f, (float) (cx1 - cx0), 0.6f));
        }
    }

    if (named)
    {
        // The name and L/R belong to the whole region: placed at its left edge, or the view's when it starts left of
        // the view, and drawn only on the part painted here (a selected part paints them again in its own colours).
        // The view, not 'area': a partial repaint must not move them.
        const int rx0 = xi (c.position), rx1 = juce::jmax (rx0 + 1, xi (c.end()));
        const auto whole = juce::Rectangle<int> (rx0, laneY + clipTop, rx1 - rx0, clipHeight).reduced (1);
        const int left = juce::jmax (whole.getX(), 0), right = juce::jmin (whole.getRight(), getWidth());
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (inner);

        if (bands == 2 && right - left > 13)
        {
            g.setColour (style.wave);
            g.setFont (latin (9.0f));
            g.drawText ("L", left + 3, body.getY() + 1, 10, 11, juce::Justification::topLeft, false);
            g.drawText ("R", left + 3, body.getY() + bodyHeight / 2 + 1, 10, 11, juce::Justification::topLeft, false);
        }

        const auto nameBox = juce::Rectangle<int> (left, label.getY(), right - left, label.getHeight()).reduced (4, 0);
        if (c.name.isNotEmpty() && nameBox.getWidth() > 4)
        {
            g.setColour (style.labelText);
            g.setFont (words (11.0f));
            g.drawText (c.name, nameBox, juce::Justification::centredLeft, true);
        }
    }

    g.setColour (style.ring);
    g.drawRect (inner, 1);
    g.setColour (style.edge);
    g.drawRect (box, 1);
}

void StudioTimeline::paintFade (juce::Graphics& g, double x0, double x1, int laneY, int clipHeight, bool fadeIn)
{
    using namespace look;
    if (x1 - x0 < 0.5)
        return;

    // the gain the engine applies (look::fadeGain), and the part it takes away shaded above it
    // only the part in view: deep in, a fade runs far past the window (and JUCE's 24.8 fixed point)
    const auto view = g.getClipBounds();
    const double v0 = juce::jmax (x0, (double) view.getX() - 2.0), v1 = juce::jmin (x1, (double) view.getRight() + 2.0);
    if (v1 - v0 < 0.5)
        return;
    const float top = (float) (laneY + fadeTop), bottom = (float) (laneY + clipHeight);
    const int steps = juce::jlimit (1, 64, (int) ((v1 - v0) / 3.0));
    juce::Path line;
    for (int i = 0; i <= steps; ++i)
    {
        const double x = v0 + (v1 - v0) * (double) i / (double) steps;
        const float u = (float) ((x - x0) / (x1 - x0));
        const float y = bottom - fadeGain (fadeIn ? u : 1.0f - u) * (bottom - top);
        if (i == 0)
            line.startNewSubPath ((float) x, y);
        else
            line.lineTo ((float) x, y);
    }

    juce::Path shade (line);
    shade.lineTo ((float) v1, top);
    shade.lineTo ((float) v0, top);
    shade.closeSubPath();

    g.setColour (fadeShade);
    g.fillPath (shade);
    g.setColour (fadeLine);
    g.strokePath (line, juce::PathStrokeType (1.0f));
}

bool StudioTimeline::sampleColumns (const Clip& c, Frames f0, Frames f1, int width, int channel)
{
    const auto frames = f1 - f0;
    if (width <= 0 || frames <= 0 || frames > std::numeric_limits<int>::max()
        || ! engine.getPeaks().readSamples (c.file, c.sourceStart + (f0 - c.position), (int) frames, channel, samples))
        return false;
    mins.assign ((size_t) width, 1.0f);
    maxs.assign ((size_t) width, -1.0f);   // a column with no samples
    // the same integer column edges as PeakStore::get
    const auto edge = [=] (int x) { return (frames / width) * x + ((frames % width) * x) / width; };
    for (int x = 0; x < width; ++x)
    {
        const auto a = edge (x), b = juce::jmin (frames, juce::jmax (a + 1, edge (x + 1)));
        if (a >= frames)
            continue;
        const auto range = juce::FloatVectorOperations::findMinAndMax (samples.data() + a, (int) (b - a));
        mins[(size_t) x] = range.getStart();
        maxs[(size_t) x] = range.getEnd();
    }
    return true;
}

void StudioTimeline::paintSampleLine (juce::Graphics& g, juce::Rectangle<int> band, const Clip& c, Frames from, Frames to,
                                      int cx0, int cx1, int channel, juce::Colour colour)
{
    // one sample past each side of the view, so the line runs on to its edges
    const auto a = juce::jlimit (from, to - 1, frameAt (cx0) - 1), b = juce::jlimit (from, to - 1, frameAt (cx1) + 1);
    if (b < a || b - a >= std::numeric_limits<int>::max())
        return;
    const auto count = (int) (b - a + 1);
    if (! engine.getPeaks().readSamples (c.file, c.sourceStart + (a - c.position), count, channel, samples))
        return;
    const float mid = (float) band.getY() + (float) band.getHeight() * 0.5f;
    const float half = (float) band.getHeight() * 0.5f * 0.94f;
    const auto y = [&] (int i) { return mid - juce::jlimit (-1.0f, 1.0f, samples[(size_t) i] * (float) waveScale) * half; };

    juce::Graphics::ScopedSaveState state (g);
    g.reduceClipRegion (juce::Rectangle<int> (cx0, band.getY(), cx1 - cx0, band.getHeight()));
    g.setColour (colour);
    if (count == 1)
    {
        g.fillRect (juce::Rectangle<float> ((float) xOf (a), y (0) - 0.5f, (float) juce::jmax (1.0, pps / rate()), 1.0f));
        return;
    }
    juce::Path line;
    line.startNewSubPath ((float) xOf (a), y (0));
    for (int i = 1; i < count; ++i)
        line.lineTo ((float) xOf (a + i), y (i));
    g.strokePath (line, juce::PathStrokeType (1.0f));
}

void StudioTimeline::paintTake (juce::Graphics& g, const Clip& take, int laneY, int clipHeight, juce::Rectangle<int> area)
{
    using namespace look;
    const int x0 = xi (take.position), x1 = xi (take.end());
    const auto box = juce::Rectangle<int> (x0, laneY + clipTop, juce::jmax (0, x1 - x0), clipHeight).getIntersection (area);
    if (box.isEmpty())
        return;

    g.setColour (liveFace);
    g.fillRect (box);

    const int cx0 = box.getX(), columns = box.getWidth();
    const auto f0 = juce::jlimit (take.position, take.end(), frameAt (cx0));
    const int bands = take.fileChannels == 2 ? 2 : 1;
    const int bodyHeight = clipHeight - 2 - labelHeight;

    for (int k = 0; k < bands; ++k)
    {
        // the newest frames reach the peaks a little after the take's length counts them: as far as they have
        const auto fetch = [&] (int n)
        {
            const auto f1 = juce::jlimit (f0, take.end(), frameAt (cx0 + n));
            return n > 0 && f1 > f0
                && engine.getPeaks().get (take.file, take.sourceStart + (f0 - take.position), f1 - f0, n, k, mins, maxs);
        };

        // the longest drawable run: back off from the end, then halve the gap
        int good = 0, bad = columns + 1;
        if (fetch (columns))
            good = columns;
        else
        {
            bad = columns;
            for (int step = 1; columns - step > 0; step *= 2)
            {
                if (fetch (columns - step))
                {
                    good = columns - step;
                    break;
                }
                bad = columns - step;
            }
            while (bad - good > 1)
            {
                const int mid = (good + bad) / 2;
                if (fetch (mid))
                    good = mid;
                else
                    bad = mid;
            }
            if (good > 0 && ! fetch (good))   // mins / maxs hold the last call's columns
                good = 0;
        }

        if (good > 0)
        {
            const int bandTop = k * bodyHeight / bands, bandEnd = (k + 1) * bodyHeight / bands;
            fillTake (g, { x0, laneY + takeTop + bandTop, juce::jmax (0, x1 - x0), bandEnd - bandTop }, cx0, good, mins, maxs,
                      (float) waveScale);
        }
    }
}

void StudioTimeline::paintRange (juce::Graphics& g, juce::Rectangle<int> area)
{
    using namespace look;
    const auto& selection = controller.getSelection();
    if (! selection.isRange())
        return;

    const int a = xi (selection.start), b = juce::jmax (a + 1, xi (selection.end));   // the two 1 px edges
    if (b < area.getX() - 1 || a > area.getRight())
        return;

    // the ruler part: tinted, a 3 px cap
    g.setColour (rangeRuler);
    g.fillRect (a + 1, 0, b - a - 1, rulerHeight);
    g.setColour (rangeCap);
    g.fillRect (a + 1, 0, b - a - 1, 3);
    g.setColour (rangeEdge);
    g.fillRect (a, 0, 1, rulerHeight);
    g.fillRect (b, 0, 1, rulerHeight);

    // the selected tracks' lanes
    juce::Graphics::ScopedSaveState state (g);
    g.reduceClipRegion (0, topHeight, getWidth(), lanesHeight());
    const auto& tracks = controller.getSession().tracks;
    for (int row = 0; row < (int) tracks.size(); ++row)
    {
        if (! listed (selection.tracks, tracks[(size_t) row].id))
            continue;
        const int y = laneTop (row);
        const int laneHeight = tracks[(size_t) row].height;
        g.setColour (rangeLane);
        g.fillRect (a + 1, y, b - a - 1, laneHeight);
        g.setColour (rangeEdge);
        g.fillRect (a, y, 1, laneHeight);
        g.fillRect (b, y, 1, laneHeight);
    }
}

void StudioTimeline::paintPlayhead (juce::Graphics& g)
{
    using namespace look;
    const int x = playheadX();
    if (x < -6 || x > getWidth() + 6)
        return;
    g.setColour (playhead);
    g.fillRect (x, 0, 1, getHeight());
    icon::draw (g, caret, { (float) x - 5.0f, 0.0f, 11.0f, 9.0f }, playheadCaret, true);
}

//==============================================================================
StudioTimeline::Hit StudioTimeline::zoneAt (juce::Point<int> p) const
{
    Hit hit;
    if (p.y < look::rulerHeight)
    {
        hit.zone = Zone::ruler;
        return hit;
    }
    if (p.y < look::topHeight)
    {
        hit.marker = markerAt (p);
        hit.zone = hit.marker.isNull() ? Zone::markerLane : Zone::marker;
        return hit;
    }

    if (const int edge = heightRowAt (p.y); edge >= 0)
    {
        hit.zone = Zone::height;
        hit.row = edge;
        return hit;
    }

    hit.row = rowAt (p.y);
    if (hit.row < 0)
        return hit;   // below the last lane

    hit.zone = Zone::lane;
    const int top = laneTop (hit.row) + clipTop;
    const auto& track = controller.getSession().tracks[(size_t) hit.row];
    const int clipHeight = regionHeight (track);
    if (p.y < top || p.y >= top + clipHeight)
        return hit;

    for (const auto& c : track.clips)
    {
        const int x0 = xi (c.position), x1 = juce::jmax (x0 + 1, xi (c.end()));
        if (p.x < x0 || p.x >= x1)
            continue;

        hit.clip = c.id;
        if (controller.isRecording())
        {
            hit.zone = Zone::select;   // no region edits while a take runs
            return hit;
        }

        // narrow regions keep their middle: the corners and the ends shrink
        const int w = x1 - x0, column = p.x - x0, dy = p.y - top;
        const int corner = juce::jmin (fadeCornerWidth, w / 3), edge = juce::jmin (trimWidth, w / 4);
        if (dy < fadeCornerHeight && column < corner)
            hit.zone = Zone::fadeIn;
        else if (dy < fadeCornerHeight && column >= w - corner)
            hit.zone = Zone::fadeOut;
        else if (dy >= fadeCornerHeight && column < edge)
            hit.zone = Zone::trimStart;
        else if (dy >= fadeCornerHeight && column >= w - edge)
            hit.zone = Zone::trimEnd;
        else
            hit.zone = dy < clipHeight / 2 ? Zone::select : Zone::grab;
        return hit;
    }

    return hit;
}

juce::MouseCursor StudioTimeline::cursorFor (Zone zone) const
{
    switch (zone)
    {
        case Zone::lane:
        case Zone::select:    return selectCursor;
        case Zone::grab:      return grabCursor;
        case Zone::trimStart: return trimStartCursor;
        case Zone::trimEnd:   return trimEndCursor;
        case Zone::fadeIn:    return fadeInCursor;
        case Zone::fadeOut:   return fadeOutCursor;
        case Zone::height:    return heightCursor;
        case Zone::marker:    return juce::MouseCursor::PointingHandCursor;   // a click goes there
        case Zone::ruler:
        case Zone::markerLane:
        case Zone::none:      break;
    }
    return juce::MouseCursor::NormalCursor;
}

void StudioTimeline::selectRows (Frames a, Frames b, int rowA, int rowB)
{
    const auto& tracks = controller.getSession().tracks;
    if (tracks.empty())
        return;

    const int last = (int) tracks.size() - 1;
    rowA = juce::jlimit (0, last, rowA);
    rowB = juce::jlimit (0, last, rowB);

    Selection s;
    s.start = juce::jmax<Frames> (0, juce::jmin (a, b));
    s.end = juce::jmax<Frames> (0, juce::jmax (a, b));
    for (int r = juce::jmin (rowA, rowB); r <= juce::jmax (rowA, rowB); ++r)
        s.tracks.push_back (tracks[(size_t) r].id);
    controller.setSelection (s);
}

void StudioTimeline::selectClip (const juce::Uuid& id)
{
    const auto found = controller.getSession().findClip (id);
    if (found.first == nullptr || found.second == nullptr)
        return;

    Selection s;
    s.start = found.second->position;
    s.end = found.second->end();
    s.tracks.push_back (found.first->id);
    controller.setSelection (s);
}

void StudioTimeline::mouseMove (const juce::MouseEvent& e)
{
    const auto hit = zoneAt (e.getPosition());
    setMouseCursor (cursorFor (hit.zone));
    setHeightHandle (hit.zone == Zone::height ? hit.row : -1);
}

void StudioTimeline::mouseExit (const juce::MouseEvent&)
{
    if (drag.zone != Zone::height)
        setHeightHandle (-1);
}

void StudioTimeline::mouseDown (const juce::MouseEvent& e)
{
    finishMarkerName();   // a press here keeps the name being typed before it does anything else
    drag = {};
    markerPreview.reset();
    markerOff = false;
    if (e.mods.isPopupMenu())
    {
        if (const auto id = markerAt (e.getPosition()); ! id.isNull())
        {
            showMarkerMenu (id, e.getScreenPosition());   // 이름 바꾸기 / 삭제
            return;
        }
        // gom 2026-12-11 A안: "트랙 아래 빈 곳 우클릭도 트랙 추가"
        if (e.y >= look::topHeight && rowAt (e.y) < 0 && onEmptyAreaMenu)
            onEmptyAreaMenu (e.getScreenPosition());
        return;
    }

    const auto hit = zoneAt (e.getPosition());
    drag.zone = hit.zone;
    const auto& tracks = controller.getSession().tracks;
    if (hit.row >= 0) drag.track = tracks[(size_t) hit.row].id;
    drag.clip = hit.clip;
    drag.anchor = frameAt (e.position.x);
    beginDragAutoRepeat (40);

    switch (hit.zone)
    {
        case Zone::ruler:
        case Zone::markerLane:   // the lane's empty part: as the ruler
            controller.setPlayhead (juce::jmax<Frames> (0, drag.anchor));
            break;

        case Zone::marker:
            // nothing yet: let go where it went down, it goes there; dragged, it moves (or goes, off the lane)
            for (const auto& m : controller.getSession().markers)
                if (m.id == hit.marker)
                    drag.markerFrom = m.position;
            drag.marker = hit.marker;
            drag.from = e.position;
            break;

        case Zone::height:
        {
            drag.height = tracks[(size_t) hit.row].height;
            drag.fromY = e.position.y;
            setHeightHandle (hit.row);
            break;
        }

        case Zone::lane:
        case Zone::select:
        {
            const auto& selection = controller.getSelection();
            const int first = selection.tracks.empty() ? -1 : rowOf (selection.tracks.front());
            const int last = selection.tracks.empty() ? -1 : rowOf (selection.tracks.back());

            if (e.mods.isShiftDown() && first >= 0 && last >= 0)
            {
                // Shift: the selection grows to the click, from its far end (time and tracks)
                drag.anchor = std::abs (drag.anchor - selection.start) > std::abs (drag.anchor - selection.end) ? selection.start : selection.end;
                const int anchorRow = std::abs (hit.row - first) > std::abs (hit.row - last) ? first : last;
                drag.track = tracks[(size_t) anchorRow].id;
                selectRows (drag.anchor, frameAt (e.position.x), anchorRow, hit.row);
            }
            else
            {
                selectRows (drag.anchor, drag.anchor, hit.row, hit.row);   // a click: the insertion point (and the playhead)
            }
            break;
        }

        case Zone::grab:
        case Zone::trimStart:
        case Zone::trimEnd:
        case Zone::fadeIn:
        case Zone::fadeOut:
        {
            const auto* c = controller.getSession().findClip (hit.clip).second;
            if (c == nullptr)
            {
                drag.zone = Zone::none;
                break;
            }
            drag.clipPosition = c->position;
            drag.clipEnd = c->end();
            drag.fadeIn = c->fadeIn;
            drag.fadeOut = c->fadeOut;
            if (! controller.beginGesture())   // the drag is one undo step; refused while a take runs
            {
                drag.zone = Zone::none;
                break;
            }
            drag.gesture = true;
            if (hit.zone == Zone::grab)
                selectClip (hit.clip);
            break;
        }

        case Zone::none:
            break;
    }
}

void StudioTimeline::mouseDrag (const juce::MouseEvent& e)
{
    if (drag.zone == Zone::none)
        return;
    autoScroll (e.getPosition());
    dragTo (e.position);
}

void StudioTimeline::autoScroll (juce::Point<int> p)
{
    if (drag.zone == Zone::height)
        return;   // the view stays put while a track's height changes
    const int w = getWidth();
    const int over = p.x < 0 ? p.x : (p.x >= w ? p.x - w + 1 : 0);
    if (over != 0)
        setStart (start + juce::jlimit (-40, 40, over) * 0.5 / pps);

    if (drag.zone == Zone::lane || drag.zone == Zone::select)
    {
        const int overY = p.y < look::topHeight ? p.y - look::topHeight : (p.y >= getHeight() ? p.y - getHeight() + 1 : 0);
        if (overY != 0)
            setScrollY (scrollY + juce::jlimit (-30, 30, overY) / 2);
    }
}

void StudioTimeline::dragTo (juce::Point<float> p)
{
    const auto at = frameAt (p.x);
    const auto moved = at - drag.anchor;

    switch (drag.zone)
    {
        case Zone::ruler:
        case Zone::markerLane:
            controller.setPlayhead (juce::jmax<Frames> (0, at));
            break;

        case Zone::marker:
            // a few pixels on it is a drag: the marker is drawn where it goes, faded off the lane (removed when let go)
            if (! drag.markerMoved && p.getDistanceFrom (drag.from) < 4.0f)
                break;
            drag.markerMoved = true;
            markerPreview = juce::jmax<Frames> (0, drag.markerFrom + moved);
            markerOff = markerDraggedOff (p);
            setMouseCursor (grabCursor);
            repaintMarkers();
            break;

        case Zone::height:
            controller.setTrackHeight (drag.track, drag.height + juce::roundToInt (p.y - drag.fromY));
            break;

        case Zone::lane:
        case Zone::select:
            selectRows (drag.anchor, at, rowOf (drag.track), rowFor ((int) std::floor (p.y)));
            break;

        case Zone::grab:
            controller.moveClip (drag.clip, juce::jmax<Frames> (0, drag.clipPosition + moved));
            selectClip (drag.clip);
            break;

        case Zone::trimStart:
            // a region never trims away to nothing: at least a pixel stays
            controller.trimStart (drag.clip, juce::jmax<Frames> (0, juce::jmin (drag.clipPosition + moved,
                                                         juce::jmax (drag.clipPosition, drag.clipEnd - framesPerPixel()))));
            break;

        case Zone::trimEnd:
            controller.trimEnd (drag.clip, juce::jmax (drag.clipEnd + moved,
                                                       juce::jmin (drag.clipEnd, drag.clipPosition + framesPerPixel())));
            break;

        case Zone::fadeIn:
            controller.setFades (drag.clip, moved == 0 ? drag.fadeIn : juce::jmax<Frames> (0, at - drag.clipPosition), drag.fadeOut);
            break;

        case Zone::fadeOut:
            controller.setFades (drag.clip, drag.fadeIn, moved == 0 ? drag.fadeOut : juce::jmax<Frames> (0, drag.clipEnd - at));
            break;

        case Zone::none:
            break;
    }
}

void StudioTimeline::mouseUp (const juce::MouseEvent& e)
{
    if (! drag.marker.isNull())
    {
        // a click goes to the marker (a double click then names it); a drag moves it, off the lane removes it
        const auto id = drag.marker;
        const auto from = drag.markerFrom;
        const auto to = markerPreview;
        const bool moved = drag.markerMoved, off = markerOff;
        drag = {};
        markerPreview.reset();
        markerOff = false;
        if (! moved)
        {
            if (e.getNumberOfClicks() < 2)   // a double click's second press names it: playing, no second start
                controller.locate (from);
        }
        else if (off) controller.removeMarker (id);
        else if (to) controller.moveMarker (id, *to);
        repaintMarkers();
    }

    if (drag.gesture)
    {
        controller.endGesture();
        if (drag.zone == Zone::grab)
            selectClip (drag.clip);
    }
    drag = {};
    const auto hit = zoneAt (e.getPosition());
    setMouseCursor (cursorFor (hit.zone));
    setHeightHandle (hit.zone == Zone::height ? hit.row : -1);
}

void StudioTimeline::mouseDoubleClick (const juce::MouseEvent& e)
{
    // a marker's double click names it in place (DVW); the selector's takes the whole region
    const auto hit = zoneAt (e.getPosition());
    if (hit.zone == Zone::marker)
    {
        renameMarker (hit.marker);
        return;
    }
    if ((hit.zone == Zone::select || hit.zone == Zone::grab) && ! hit.clip.isNull())
        selectClip (hit.clip);
}

void StudioTimeline::wheel (const juce::MouseEvent& e, const juce::MouseWheelDetails& w, std::optional<float> x)
{
    if (e.mods.isCtrlDown() || e.mods.isCommandDown())
    {
        if (const auto d = w.deltaY != 0.0f ? w.deltaY : w.deltaX; d != 0.0f)
            zoom (std::pow (2.0, (double) d / wheelNotch * 0.5), x);
        return;
    }

    // as JUCE's Viewport: sideways, with Shift, or when every lane already shows, the wheel scrolls along
    if (w.deltaX != 0.0f || e.mods.isShiftDown() || contentHeight() <= lanesHeight())
    {
        const auto d = w.deltaX != 0.0f ? w.deltaX : w.deltaY;
        setStart (start - (double) d / wheelNotch * visibleSeconds() * 0.2);
    }
    else
    {
        setScrollY (scrollY - juce::roundToInt (w.deltaY / wheelNotch * (float) Track::defaultHeight));
    }
}

void StudioTimeline::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    wheel (e, w, e.position.x);
}

void StudioTimeline::mouseMagnify (const juce::MouseEvent& e, float scaleFactor)
{
    zoom (scaleFactor, e.position.x);
}

//==============================================================================
StudioVScroll::StudioVScroll (StudioTimeline& t)
    : timeline (t), up (look::icon::path (look::icon::caretUp)), down (look::icon::path (look::icon::caretDown))
{
    setOpaque (true);
}

juce::Rectangle<int> StudioVScroll::thumbBounds() const
{
    // the mock: 14 px below the top of the lanes, between the carets, at least 24 px
    const int view = timeline.lanesHeight(), need = timeline.contentHeight(), room = view - 28;
    if (need <= view || room <= 0)
        return {};
    const int height = juce::jmin (room, juce::jmax (24, juce::roundToInt ((double) room * view / need)));
    const int top = 14 + juce::roundToInt ((double) (room - height) * timeline.getScrollY() / (need - view));
    return { 2, look::topHeight + top, 8, height };
}

void StudioVScroll::paint (juce::Graphics& g)
{
    using namespace look;
    g.fillAll (scrollFace);
    g.setColour (scrollEdge);
    g.fillRect (0, 0, 1, getHeight());
    g.setColour (rulerEdge);
    g.fillRect (1, rulerHeight - 1, getWidth() - 1, 1);   // the corner beside the ruler and the marker lane
    g.fillRect (1, topHeight - 1, getWidth() - 1, 1);

    icon::draw (g, up, { 1.5f, (float) topHeight + 2.0f, 9.0f, 10.0f }, scrollIcon, true);
    icon::draw (g, down, { 1.5f, (float) getHeight() - 12.0f, 9.0f, 10.0f }, scrollIcon, true);

    if (const auto thumb = thumbBounds(); ! thumb.isEmpty())
    {
        g.setColour (scrollThumb);
        g.fillRect (thumb);
    }
}

void StudioVScroll::mouseDown (const juce::MouseEvent& e)
{
    dragFrom = -1;
    const int y = e.y;
    if (y < look::topHeight)
        return;

    const auto thumb = thumbBounds();
    if (y < look::topHeight + 14)
        timeline.setScrollY (timeline.getScrollY() - Track::defaultHeight);
    else if (y >= getHeight() - 14)
        timeline.setScrollY (timeline.getScrollY() + Track::defaultHeight);
    else if (thumb.isEmpty())
        return;
    else if (y < thumb.getY())
        timeline.setScrollY (timeline.getScrollY() - timeline.lanesHeight());
    else if (y >= thumb.getBottom())
        timeline.setScrollY (timeline.getScrollY() + timeline.lanesHeight());
    else
    {
        dragFrom = y;
        scrollFrom = timeline.getScrollY();
    }
}

void StudioVScroll::mouseDrag (const juce::MouseEvent& e)
{
    if (dragFrom < 0)
        return;
    const int view = timeline.lanesHeight(), need = timeline.contentHeight();
    const int travel = view - 28 - thumbBounds().getHeight();
    if (travel > 0)
        timeline.setScrollY (scrollFrom + juce::roundToInt ((double) (e.y - dragFrom) * (need - view) / travel));
}

void StudioVScroll::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    timeline.wheel (e, w, std::nullopt);
}

//==============================================================================
StudioBottomBar::StudioBottomBar (StudioTimeline& t) : timeline (t)
{
    for (auto* button : { &left, &right, &zoomOut, &zoomIn, &wavesSmaller, &wavesBigger })
        addAndMakeVisible (button);

    left.setRepeatSpeed (300, 60);
    right.setRepeatSpeed (300, 60);
    left.onClick = [this] { timeline.setStart (timeline.getStart() - timeline.visibleSeconds() * 0.1); };
    right.onClick = [this] { timeline.setStart (timeline.getStart() + timeline.visibleSeconds() * 0.1); };
    zoomOut.onClick = [this] { timeline.zoom (0.5); };
    zoomIn.onClick = [this] { timeline.zoom (2.0); };
    wavesSmaller.onClick = [this] { scaleWaves (false); };
    wavesBigger.onClick = [this] { scaleWaves (true); };

    left.setComponentID ("studio-scroll-left");
    right.setComponentID ("studio-scroll-right");
    zoomOut.setComponentID ("studio-zoom-out");
    zoomIn.setComponentID ("studio-zoom-in");
    wavesSmaller.setComponentID ("studio-wave-smaller");
    wavesBigger.setComponentID ("studio-wave-bigger");
    wavesSmaller.setTitle (tr ("파형 작게"));
    wavesBigger.setTitle (tr ("파형 크게"));
    wavesSmaller.setTooltip (wavesSmaller.getTitle());
    wavesBigger.setTooltip (wavesBigger.getTitle());
    wavesSmaller.setEnabled (timeline.getWaveScale() > 1);
    setOpaque (true);
}

void StudioBottomBar::scaleWaves (bool bigger)
{
    const int before = timeline.getWaveScale();
    timeline.scaleWaves (bigger);
    wavesSmaller.setEnabled (timeline.getWaveScale() > 1);
    wavesBigger.setEnabled (timeline.getWaveScale() < StudioTimeline::maxWaveScale);
    if (timeline.getWaveScale() != before && onWavesChanged)
        onWavesChanged();
}

void StudioBottomBar::resized()
{
    // the mock's row: 5 px in, a 180 px space, then ◀ [track] ▶ − + 2 px apart; buttons 19 x 17, the track 13 px tall;
    // the waveform's smaller / bigger 6 px after + (the 가 mock)
    const int w = getWidth();
    left.setBounds (187, 6, 19, 17);
    wavesBigger.setBounds (w - 24, 6, 19, 17);
    wavesSmaller.setBounds (w - 45, 6, 19, 17);
    zoomIn.setBounds (w - 70, 6, 19, 17);
    zoomOut.setBounds (w - 91, 6, 19, 17);
    right.setBounds (w - 112, 6, 19, 17);
    track = { 210, 8, juce::jmax (0, w - 116 - 210), 13 };
}

juce::Rectangle<int> StudioBottomBar::thumbBounds() const
{
    const int inner = track.getWidth();
    if (inner <= 0)
        return {};
    const double content = timeline.contentSeconds(), visible = timeline.visibleSeconds();
    const int width = juce::jlimit (juce::jmin (20, inner), inner, juce::roundToInt (inner * visible / juce::jmax (visible, content)));
    const double range = content - visible;
    const int x = range > 0.0 ? juce::roundToInt ((inner - width) * juce::jlimit (0.0, 1.0, timeline.getStart() / range)) : 0;
    return { track.getX() + x, track.getY() + 2, width, 9 };
}

void StudioBottomBar::paint (juce::Graphics& g)
{
    using namespace look;
    g.fillAll (bottomFace);
    g.setColour (columnEdge);
    g.fillRect (0, 0, getWidth(), 2);

    if (track.isEmpty())
        return;

    g.setColour (trackFace);
    g.fillRect (track);
    g.setColour (trackTop);
    g.fillRect (track.getX(), track.getY(), track.getWidth(), 1);
    g.setColour (trackBottom);
    g.fillRect (track.getX(), track.getBottom() - 1, track.getWidth(), 1);

    const auto thumb = thumbBounds();
    g.setColour (thumbFace);
    g.fillRect (thumb);
    g.setColour (thumbTop);
    g.fillRect (thumb.getX(), thumb.getY(), thumb.getWidth(), 1);

    // the grip: a double line 3 px wide and 5 tall in the middle
    g.setColour (thumbGrip);
    const int gx = thumb.getX() + (thumb.getWidth() - 3) / 2, gy = thumb.getY() + (thumb.getHeight() - 5) / 2;
    g.fillRect (gx, gy, 1, 5);
    g.fillRect (gx + 2, gy, 1, 5);
}

void StudioBottomBar::mouseDown (const juce::MouseEvent& e)
{
    dragFrom = -1.0f;
    if (! track.contains (e.getPosition()))
        return;

    const auto thumb = thumbBounds();
    if (e.x < thumb.getX())
        timeline.setStart (timeline.getStart() - timeline.visibleSeconds());
    else if (e.x >= thumb.getRight())
        timeline.setStart (timeline.getStart() + timeline.visibleSeconds());
    else
    {
        dragFrom = e.position.x;
        startFrom = timeline.getStart();
    }
}

void StudioBottomBar::mouseDrag (const juce::MouseEvent& e)
{
    if (dragFrom < 0.0f)
        return;
    const int travel = track.getWidth() - thumbBounds().getWidth();
    const double range = timeline.contentSeconds() - timeline.visibleSeconds();
    if (travel > 0 && range > 0.0)
        timeline.setStart (startFrom + (double) (e.position.x - dragFrom) * range / travel);
}

void StudioBottomBar::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    if (e.mods.isCtrlDown() || e.mods.isCommandDown())
    {
        timeline.wheel (e, w, std::nullopt);
        return;
    }
    // along the timeline, whichever way the wheel turns
    const auto d = w.deltaX != 0.0f ? w.deltaX : w.deltaY;
    timeline.setStart (timeline.getStart() - (double) d / wheelNotch * timeline.visibleSeconds() * 0.2);
}

} // namespace gocue::livemix::studio
