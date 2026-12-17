#pragma once

#include "StudioButtons.h"
#include "studio/StudioController.h"
#include "studio/StudioEngine.h"

#include <functional>
#include <optional>
#include <vector>

namespace gocue::livemix::studio
{

/** The ruler and the track lanes: the regions with their waveforms and fades, the selection, a take as it records and
    the playhead. The smart tool (gom 2026-12-09, Pro Tools'): in a region the top corners set the fades, the ends below
    them trim, the upper half selects a range and the lower half grabs the region and moves it along its track - free,
    nothing else moves (a cut leaves a gap; gom: "자동으로 붙이는 기능 넣지마"). An empty part of a lane selects; a click
    on the ruler moves the playhead. It also holds the view (zoom, scroll) that the headers and the scroll bars follow. */
class StudioTimeline : public juce::Component, public juce::TooltipClient
{
public:
    StudioTimeline (StudioController&, StudioEngine&);
    ~StudioTimeline() override;

    /** A marker's whole name under the mouse (markers close together show only the start of theirs). */
    juce::String getTooltip() override;
    juce::String markerTipAt (juce::Point<int>) const;

    //==============================================================================
    double getPixelsPerSecond() const noexcept { return pps; }
    double getStart() const noexcept { return start; }       // seconds at the lanes' left edge
    int getScrollY() const noexcept { return scrollY; }
    double visibleSeconds() const;
    /** What the horizontal bar scrolls over: the session, the playhead (a take as it runs), the markers and one more
        screen. */
    double contentSeconds() const;
    int lanesHeight() const;                                   // the height below the ruler
    int contentHeight() const;                                 // the tracks' lanes
    int laneTop (int row) const noexcept;                      // shared with the track headers
    int rowAt (int y) const noexcept;                          // -1 over the ruler or below the last lane
    void setStart (double seconds);
    void setScrollY (int);
    /** By 'factor' about the x given (the mouse), else about the playhead when it shows, else the middle. */
    void zoom (double factor, std::optional<float> aboutX = std::nullopt);
    /** The session or the tracks changed: the view stays inside them. */
    void contentChanged();
    /** Brings the playhead into sight (a session opened, a take stopped off screen). */
    void revealPlayhead();
    std::function<void()> onViewChanged;

    /** The waveforms' height (gom 2026-12-09): the true peaks (1) up to 32 times, doubling or halving. Kept while the
        window lives. */
    static constexpr int maxWaveScale = 32;
    int getWaveScale() const noexcept { return waveScale; }
    void scaleWaves (bool bigger);

    /** A track's height (gom 2026-12-09): its lane's bottom edge - the gap between two rows of regions - drags up or
        down, here or in the headers. The row whose edge is at 'y' (this component's y, the headers' too), else -1. */
    int heightRowAt (int y) const noexcept;
    /** The edge lit in the lanes and the headers while the mouse is over it or drags it (-1: none). */
    int getHeightHandle() const noexcept { return heightHandle.isNull() ? -1 : rowOf (heightHandle); }
    void setHeightHandle (int row);
    std::function<void()> onHeightHandleChanged;
    /** A right-click below the last lane, at this screen position: the headers' 트랙 추가 menu. */
    std::function<void (juce::Point<int>)> onEmptyAreaMenu;

    /** Markers (gom 2026-12-17 "마커 기능 넣어줘 마커 클릭하면 해당 구간으로 이동"), in their lane under the ruler as
        DVW draws them. + in the headers and the number pad's Enter put one at the playhead: named at once while it
        plays or records (마커 N), else named in place first - Enter keeps it, Esc drops it. A click on a marker (its
        diamond or its band) goes there, dragging moves it, dragged off the lane up or down it goes, a double click
        renames it in place, a right-click offers both. */
    void addMarker();
    void renameMarker (const juce::Uuid&);
    bool isNamingMarker() const noexcept { return naming; }
    /** The name being typed kept, as Enter does (nothing when none is): before anything reads the markers - 저장,
        closing, another session, 마커 추출 - and, through finishMarkerNameOnClicksIn(), on a click anywhere else in the
        window (no other part of it takes the keyboard, so JUCE leaves the focus in the field). */
    void finishMarkerName();
    void finishMarkerNameOnClicksIn (juce::Component& window);

    /** The window's timer: the playhead (a page on when it runs off the right while playing), a take growing, peaks
        read since the last tick. */
    void tick (bool peaksChanged);

    /** Wheel handling shared with the headers and the scroll bars: plain = the lanes up and down (or along when all
        lanes show), Shift or a sideways wheel = along, Ctrl = zoom about 'x'. */
    void wheel (const juce::MouseEvent&, const juce::MouseWheelDetails&, std::optional<float> x);

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void mouseMagnify (const juce::MouseEvent&, float scaleFactor) override;

private:
    enum class Zone { none, ruler, markerLane, marker, lane, select, grab, trimStart, trimEnd, fadeIn, fadeOut, height };
    struct Hit
    {
        Zone zone = Zone::none;
        int row = -1;
        juce::Uuid clip, marker = juce::Uuid::null();   // a Uuid made by default is a new random one
    };
    struct Drag
    {
        Zone zone = Zone::none;
        juce::Uuid track = juce::Uuid::null();
        juce::Uuid clip;
        Frames anchor = 0;   // the timeline frame under the mouse when it went down (may be < 0 left of zero)
        Frames clipPosition = 0, clipEnd = 0, fadeIn = 0, fadeOut = 0;
        bool gesture = false;
        int height = 0;
        float fromY = 0.0f;
        juce::Uuid marker = juce::Uuid::null();   // a marker pressed: a click goes there, a drag moves it
        Frames markerFrom = 0;
        juce::Point<float> from;
        bool markerMoved = false;
    };

    double rate() const noexcept;
    double xOf (Frames) const noexcept;
    int xi (Frames) const noexcept;
    Frames frameAt (double x) const noexcept;
    Frames framesPerPixel() const noexcept;
    int rowFor (int y) const noexcept;   // the nearest row (-1 with no tracks)
    int rowOf (const juce::Uuid& trackId) const noexcept;
    Hit zoneAt (juce::Point<int>) const;
    juce::MouseCursor cursorFor (Zone) const;
    void selectRows (Frames a, Frames b, int rowA, int rowB);
    void selectClip (const juce::Uuid& clip);
    void dragTo (juce::Point<float>);
    void autoScroll (juce::Point<int>);
    bool clampView();
    void viewChanged();
    int playheadX() const;
    void repaintPlayhead (int x);

    /** The markers as drawn: the one dragged at its new place, a new one being named at the playhead. */
    struct ShownMarker
    {
        juce::Uuid id;
        Frames position = 0;
        juce::String name;
        bool off = false;   // dragged off the lane: it goes when the mouse comes up
    };
    std::vector<ShownMarker> shownMarkers() const;
    /** The marker under p in the marker lane: a diamond first (the later where two overlap), then a band. */
    juce::Uuid markerAt (juce::Point<int>) const;
    bool markerDraggedOff (juce::Point<float>) const;
    void showMarkerMenu (const juce::Uuid&, juce::Point<int> screenPosition);
    void beginMarkerName (const juce::Uuid&, Frames at, const juce::String& text);
    void endMarkerName (bool keep);
    void placeNameEditor();
    juce::Rectangle<int> nameField() const;   // the editor and its 1 px frame
    void repaintMarkers();

    void paintRuler (juce::Graphics&, juce::Rectangle<int> area);
    void paintMarkers (juce::Graphics&, juce::Rectangle<int> area);
    void paintMarkerLines (juce::Graphics&, juce::Rectangle<int> area);
    void paintLane (juce::Graphics&, const Track&, int row, juce::Rectangle<int> area, const Clip* take);
    void paintRegion (juce::Graphics&, const Clip&, Frames from, Frames to, int laneY, int clipHeight, const look::RegionLook&, bool named,
                      juce::Rectangle<int> area);
    void paintFade (juce::Graphics&, double x0, double x1, int laneY, int clipHeight, bool fadeIn);
    // closer than the peaks reach: the clip's own samples, as min / max columns or, past a few a pixel, as a line
    bool sampleColumns (const Clip&, Frames f0, Frames f1, int width, int channel);
    void paintSampleLine (juce::Graphics&, juce::Rectangle<int> band, const Clip&, Frames from, Frames to, int cx0, int cx1,
                          int channel, juce::Colour);
    void paintTake (juce::Graphics&, const Clip& take, int laneY, int clipHeight, juce::Rectangle<int> area);
    void paintRange (juce::Graphics&, juce::Rectangle<int> area);
    void paintPlayhead (juce::Graphics&);

    StudioController& controller;
    StudioEngine& engine;
    double pps = 10.0, start = 0.0;   // the mock's 10 px a second
    int scrollY = 0;
    int waveScale = 1;
    juce::Uuid heightHandle = juce::Uuid::null();
    Drag drag;
    int lastPlayheadX = -100000;
    bool wasPlaying = false, wasRecording = false;
    Frames lastTakeEnd = -1;
    juce::uint32 lastFullRepaint = 0;
    std::vector<float> mins, maxs, samples;
    juce::TextEditor nameEditor;                   // a marker's name in place
    juce::Uuid namedMarker = juce::Uuid::null();   // ...null for a new marker, at 'namedAt'
    Frames namedAt = 0;
    bool naming = false;
    struct ClickAway final : juce::MouseListener   // finishMarkerNameOnClicksIn(): a press outside the field keeps it
    {
        explicit ClickAway (StudioTimeline& t) : timeline (t) {}
        void mouseDown (const juce::MouseEvent&) override;
        StudioTimeline& timeline;
    } clickAway { *this };
    juce::Component::SafePointer<juce::Component> clickWindow;
    std::optional<Frames> markerPreview;           // the dragged marker's place until the mouse comes up
    bool markerOff = false;                        // ...off the lane: removed when let go
    juce::Path caret;
    juce::MouseCursor selectCursor, grabCursor, trimStartCursor, trimEndCursor, fadeInCursor, fadeOutCursor, heightCursor;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioTimeline)
};

//==============================================================================
/** The lanes' vertical scroll bar (11 px); its top 18 px are the corner beside the ruler. */
class StudioVScroll : public juce::Component
{
public:
    explicit StudioVScroll (StudioTimeline&);
    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

private:
    juce::Rectangle<int> thumbBounds() const;
    StudioTimeline& timeline;
    juce::Path up, down;
    int dragFrom = -1, scrollFrom = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioVScroll)
};

//==============================================================================
/** The bottom bar: ◀ the horizontal scroll bar ▶, − + (zoom) and the waveforms smaller / bigger (the 가 mock, gom
    2026-12-09 "추천으로가자"). */
class StudioBottomBar : public juce::Component
{
public:
    explicit StudioBottomBar (StudioTimeline&);
    /** The two wave buttons, the top bar's 파형 크기 and Ctrl+Alt+[ / ] in the window (Pro Tools' keys). */
    void scaleWaves (bool bigger);
    std::function<void()> onWavesChanged;   // after scaleWaves() changed the waveforms' height
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

private:
    juce::Rectangle<int> thumbBounds() const;
    StudioTimeline& timeline;
    BarIconButton left { look::icon::caretLeft, true }, right { look::icon::caretRight, true },
                  zoomOut { look::icon::minus, false }, zoomIn { look::icon::plus, false },
                  wavesSmaller { look::icon::squashed (look::icon::waveSine, 0.35f), false },
                  wavesBigger { look::icon::waveSine, false };
    juce::Rectangle<int> track;
    float dragFrom = -1.0f;
    double startFrom = 0.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioBottomBar)
};

} // namespace gocue::livemix::studio
