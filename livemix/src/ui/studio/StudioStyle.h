#pragma once

#include "Localisation.h"
#include "studio/StudioModel.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cmath>
#include <initializer_list>
#include <iterator>

/** The 레코딩 window's look: the DVW edit window gom approved (2026-10-16, Pro Tools like), colour for colour as the
    2nd mock carries it (tools/claude_harness/lm_recedit/mock/rec_window.html; gom 2026-12-09 "이대로 진행"). Sizes are
    the mock's CSS pixels and font sizes its CSS font sizes (JUCE point heights): the edit area does not use the app's
    pt() scale. The window's menu bar and the export window are the app's own look. */
namespace gocue::livemix::studio::look
{
using C = juce::Colour;

// the top bar
const C barFace        { 0xff2d2d2d };
const C barTopEdge     { 0xff3c3c3c };
const C barBottomEdge  { 0xff101010 };   // 3 px
const C divider        { 0xff3b3b3b };
const C counterFace    { 0xff010101 };
const C counterDark    { 0xff151515 };   // its 3 px frame, top and left
const C counterLight   { 0xff414141 };   // right and bottom
const C counterText    { 0xff57dd94 };
const C captionText    { 0xffa7a7a7 };
const C messageText    { 0xffbebebe };
const C warningText    { 0xffef8f89 };   // 5.9:1 on barFace

// Pro Tools buttons (the mock's pt-button)
const C ptFace         { 0xff4f4f4f };
const C ptText         { 0xffececec };
const C ptTop          { 0xff686868 };
const C ptLeft         { 0xff626262 };
const C ptDark         { 0xff222222 };   // right and bottom
const C ptOnFace       { 0xff267da4 };
const C ptOnTop        { 0xff53a1be };
const C ptOnLeft       { 0xff4e9bb9 };
const C ptOnDark       { 0xff153e50 };
const C ptOnText       { 0xffd0e4ed };
const C ptOffFace      { 0xff4a4a4a };
const C ptOffText      { 0xffa0a0a0 };
const C wellFace       { 0xff111111 };   // the 합방 choice's frame
const C wellDark       { 0xff121212 };
const C wellLight      { 0xff464646 };

// transport
const C transportFace  { 0xff414141 };
const C stopIcon       { 0xff59a9cf };
const C playIcon       { 0xff6dd79b };
const C recordIcon     { 0xffc56e69 };
const C playOnFace     { 0xff262626 };
const C playOnDark     { 0xff1e1e1e };   // top and left
const C playOnLight    { 0xff3a3a3a };
const C recordOnTop    { 0xffd17f7a };   // the lit face's gradient
const C recordOnBottom { 0xffc56e69 };
const C recordOnIcon   { 0xffececec };
const C recordOnLight  { 0xffdf9a96 };   // top and left
const C recordOnDark   { 0xff6e3431 };

// the edit area
const C cornerFace     { 0xff232323 };
const C rulerFace      { 0xff333b3e };
const C rulerEdge      { 0xff1a1a1a };
const C rulerTick      { 0xff61676a };
const C rulerText      { 0xffbcbcbc };
const C headerFace     { 0xff2d2d2d };
const C columnEdge     { 0xff111111 };   // header column right edge, lane separators
const C cornerBottom   { 0xff121212 };
const C laneFace       { 0xff1e1e1e };
const C gridMajor      { 0xff3b3b3b };
const C gridMinor      { 0xff292929 };
const C scrollFace     { 0xff222222 };
const C scrollEdge     { 0xff141414 };
const C scrollIcon     { 0xff8d8d8d };
const C scrollThumb    { 0xff3e3e3e };

// track headers
const C stripEdge      { 0xff151515 };
const C nameFace       { 0xff202020 };
const C nameEdge       { 0xff4b4b4b };
const C nameText       { 0xffcbcbcb };
const C nameSelEdge    { 0xff1d5aca };
const C nameSelText    { 0xffe1e1e1 };
const C tbEdge         { 0xff202020 };
const C tbRing         { 0xff727272 };
const C tbTop          { 0xff595959 };
const C tbBottom       { 0xff454545 };
const C tbText         { 0xffececec };
const C tbDot          { 0xffbebebe };
const C tbDark         { 0xff171717 };   // the text / dot of a lit I, S and ●
const C meterFace      { 0xff0d1009 };
const C meterEdge      { 0xff151810 };
const C meterColumn    { 0xff10110b };
const C meterFill      { 0xff44ce62 };
const C meterClip      { 0xffef4444 };   // a column's top 3 px for 3 s after the raw input reached 0 dBFS (the app's meter red)

/** The track colours, top to bottom (the mock's eight). */
inline C trackColour (int index)
{
    static constexpr juce::uint32 colours[] = { 0xff3b5770, 0xff68633b, 0xff405640, 0xff6d6541,
                                                0xff206ba4, 0xff651f99, 0xffaf8926, 0xff4c5260 };
    return C (colours[(size_t) juce::jmax (0, index) % std::size (colours)]);
}

/** A track button's lit faces (the ring is the inset 1 px line). */
struct ButtonLit { C top, bottom, ring, text; };
const ButtonLit litRecord { C (0xffd07f7a), C (0xffb9625d), C (0xffce8480), tbDark };
const ButtonLit litInput  { C (0xff5b8765), C (0xff486e51), C (0xff6b8f74), tbDark };
const ButtonLit litSolo   { C (0xffc49a42), C (0xffa9802c), C (0xffc49e54), tbDark };
const ButtonLit litMute   { C (0xffaa672c), C (0xff92521b), C (0xffaf7544), tbText };

// regions
struct RegionLook { C fill, edge, ring, wave, labelFill, labelText, grid; };
const RegionLook region   { C (0xff293a44), C (0xff0d1519), C (0xff5c727f), C (0xff5690b2), C (0xff24353f), C (0xffc5cbd0),
                            C (155, 176, 187).withAlpha (0.23f) };
const RegionLook selected { C (0xff468ebd), C (0xffa2c1cd), C (0xff95b8cb), C (0xff223a47), C (0xff468ebd), C (0xff182e39),
                            C (29, 60, 78).withAlpha (0.25f) };
const C fadeShade      { C (0xff10191d).withAlpha (0.65f) };
const C fadeLine       { 0xffb2c6ce };
const C liveFace       { C (197, 110, 105).withAlpha (0.25f) };
const C liveBar        { 0xffececec };
const C rangeEdge      { 0xff799ba8 };
const C rangeRuler     { C (112, 158, 178).withAlpha (0.15f) };
const C rangeLane      { C (115, 152, 171).withAlpha (0.08f) };
const C rangeCap       { 0xff97afba };
const C playhead       { 0xffa34337 };
const C playheadCaret  { 0xffb35d4d };

// markers (gom 2026-12-17): DVW's marker ruler as it is (MarkerPaint.h, its tokens from PT's first Marker ruler) -
// a diamond at the exact time, a band to the next marker with the name, a 1 px line down the lanes
const C markerLane     { 0xff262626 };
const C markerHead     { 0xff3e45ff };
const C markerHeadEdge { 0xff111111 };
const C markerBand     { 0xff41506e };
const C markerText     { 0xffececec };
const C markerLaneEdge { 0xff242424 };
const C markerField    { 0xff1b2030 };   // a name being typed: the band darkened, framed in markerHead

// the bottom bar
const C bottomFace     { 0xff1e1e1e };
const C bottomButton   { 0xff333333 };
const C bottomIcon     { 0xff939393 };
const C bottomLight    { 0xff3c3c3c };   // a button's top and left
const C bottomDark     { 0xff202020 };
const C trackFace      { 0xff1c1c1c };
const C trackTop       { 0xff151515 };
const C trackBottom    { 0xff303030 };
const C thumbFace      { 0xff3c3c3c };
const C thumbTop       { 0xff484848 };
const C thumbGrip      { 0xff777777 };

// sizes
constexpr int menuHeight = 30, toolbarHeight = 82, bottomHeight = 26;
constexpr int headerWidth = 190, scrollWidth = 11, rulerHeight = 18;
constexpr int markerHeight = 18, topHeight = rulerHeight + markerHeight;   // the marker lane; the lanes start below both

//==============================================================================
/** Arial, the DVW edit window's face (names, the ruler, the I S M buttons); other letters from the app's typeface. */
inline juce::Font latin (float px, bool bold = true)
{
    return juce::Font (juce::FontOptions().withName ("Arial").withStyle (bold ? "Bold" : "Regular").withPointHeight (px)
                           .withFallbacks ({ uiTypefaceFor (currentLanguage()), "Malgun Gothic" }));
}

/** The app's typeface (Malgun Gothic, Segoe UI or Yu Gothic UI): the top bar's words and the region names. */
inline juce::Font words (float px, bool bold = true)
{
    return juce::Font (juce::FontOptions().withName (uiTypefaceFor (currentLanguage())).withStyle (bold ? "Bold" : "Regular")
                           .withPointHeight (px).withFallbacks ({ "Malgun Gothic" }));
}

/** The time counter: Segoe UI Semibold 28, letter spacing 0.3 px, its digits all one width (tnum): Segoe UI's own
    digits differ ('1' is narrower than '0'), and the centred time shook left and right while it ran. */
inline juce::Font counter()
{
    return juce::Font (juce::FontOptions().withName ("Segoe UI").withStyle ("Semibold").withPointHeight (28.0f)
                           .withKerningFactor (0.3f / 28.0f).withFeatureEnabled ("tnum"));
}

//==============================================================================
/** A 1 px frame lit from one side (CSS border colours top / right / bottom / left), 'width' rings deep. */
inline void bevel (juce::Graphics& g, juce::Rectangle<int> r, C top, C right, C bottom, C left, int width = 1)
{
    for (int i = 0; i < width && r.getWidth() > 1 && r.getHeight() > 1; ++i, r = r.reduced (1))
    {
        g.setColour (top);    g.fillRect (r.getX(), r.getY(), r.getWidth(), 1);
        g.setColour (left);   g.fillRect (r.getX(), r.getY() + 1, 1, r.getHeight() - 1);
        g.setColour (bottom); g.fillRect (r.getX() + 1, r.getBottom() - 1, r.getWidth() - 1, 1);
        g.setColour (right);  g.fillRect (r.getRight() - 1, r.getY() + 1, 1, r.getHeight() - 2);
    }
}

//==============================================================================
/** Tabler Icons 3.48.0 (MIT), the mock's icons: paths in a 24 x 24 box. */
namespace icon
{
    constexpr const char* stop   = "M5 7a2 2 0 0 1 2 -2h10a2 2 0 0 1 2 2v10a2 2 0 0 1 -2 2h-10a2 2 0 0 1 -2 -2l0 -10";
    constexpr const char* play   = "M7 4v16l13 -8l-13 -8";
    constexpr const char* record = "M5 12a7 7 0 1 0 14 0a7 7 0 1 0 -14 0";
    constexpr const char* caretDown  = "M6 10l6 6l6 -6h-12";
    constexpr const char* caretUp    = "M18 14l-6 -6l-6 6h12";
    constexpr const char* caretLeft  = "M14 6l-6 6l6 6v-12";
    constexpr const char* caretRight = "M10 18l6 -6l-6 -6v12";
    constexpr const char* minus  = "M5 12l14 0";
    constexpr const char* plus   = "M12 5l0 14M5 12l14 0";
    constexpr const char* repeat = "M4 12v-3a3 3 0 0 1 3 -3h13m-3 -3l3 3l-3 3M20 12v3a3 3 0 0 1 -3 3h-13m3 3l-3 -3l3 -3";
    constexpr const char* waveSine = "M21 12h-2c-.894 0 -1.662 -.857 -1.761 -2c-.296 -3.45 -.749 -6 -2.749 -6s-2.5 3.582 -2.5 8"
                                     "s-.5 8 -2.5 8s-2.452 -2.547 -2.749 -6c-.1 -1.147 -.867 -2 -1.763 -2h-2";
    constexpr const char* separatorHorizontal = "M4 12l16 0M8 8l4 -4l4 4M16 16l-4 4l-4 -4";
    // the [레코딩] menu's 새로 만들기 and 불러오기 (Tabler's folder-plus and folder-open, from tabler-icons main)
    constexpr const char* folderPlus = "M12 19h-7a2 2 0 0 1 -2 -2v-11a2 2 0 0 1 2 -2h4l3 3h7a2 2 0 0 1 2 2v3.5M16 19h6M19 16v6";
    constexpr const char* folderOpen = "M5 19l2.757 -7.351a1 1 0 0 1 .936 -.649h12.307a1 1 0 0 1 .986 1.164l-.996 5.211"
                                       "a2 2 0 0 1 -1.964 1.625h-14.026a2 2 0 0 1 -2 -2v-11a2 2 0 0 1 2 -2h4l3 3h7a2 2 0 0 1 2 2v2";
    // 녹음 모니터's device not playing (Tabler's outline alert-triangle, 3.48.0)
    constexpr const char* alertTriangle = "M12 9v4M10.363 3.591l-8.106 13.534a1.914 1.914 0 0 0 1.636 2.871h16.214"
                                          "a1.914 1.914 0 0 0 1.636 -2.87l-8.106 -13.536a1.914 1.914 0 0 0 -3.274 0M12 16h.01";
    // a 합방 partner's raw sound track (Tabler's outline users, 3.48.0)
    constexpr const char* users = "M5 7a4 4 0 1 0 8 0a4 4 0 1 0 -8 0M3 21v-2a4 4 0 0 1 4 -4h4a4 4 0 0 1 4 4v2"
                                  "M16 3.13a4 4 0 0 1 0 7.75M21 21v-2a4 4 0 0 0 -3 -3.85";

    inline juce::Path path (const char* svg) { return juce::Drawable::parseSVGPath (svg); }

    /** An icon pressed toward its middle line (the bottom bar's flat waveform). */
    inline juce::Path squashed (const char* svg, float heightScale)
    {
        auto p = path (svg);
        p.applyTransform (juce::AffineTransform::scale (1.0f, heightScale, 12.0f, 12.0f));
        return p;
    }

    /** Draws a 24 x 24 icon scaled evenly into the middle of 'box': filled (the carets) or stroked 2 units wide with round
        ends, as Tabler draws them. */
    inline void draw (juce::Graphics& g, const juce::Path& icon24, juce::Rectangle<float> box, C colour, bool filled)
    {
        const float side = juce::jmin (box.getWidth(), box.getHeight()), scale = side / 24.0f;
        const auto t = juce::AffineTransform::scale (scale)
                           .translated (box.getCentreX() - side * 0.5f, box.getCentreY() - side * 0.5f);
        g.setColour (colour);
        if (filled)
            g.fillPath (icon24, t);
        else
            g.strokePath (icon24, juce::PathStrokeType (2.0f * scale, juce::PathStrokeType::curved, juce::PathStrokeType::rounded), t);
    }
}

/** The smart tool's cursors (the mock's 5th sheet): Tabler outlines, black 2 over white 5, drawn at twice the size. */
inline juce::MouseCursor makeCursor (std::initializer_list<const char*> svgPaths, juce::Point<int> hotSpot, bool mirrored = false)
{
    constexpr int size = 24;
    constexpr float scale = 2.0f;
    juce::Image image (juce::Image::ARGB, (int) (size * scale), (int) (size * scale), true);
    {
        juce::Graphics g (image);
        auto t = juce::AffineTransform::scale (scale);
        if (mirrored)
            t = juce::AffineTransform (-1.0f, 0.0f, (float) size, 0.0f, 1.0f, 0.0f).followedBy (t);

        for (const int pass : { 0, 1 })
        {
            g.setColour (pass == 0 ? juce::Colours::white : juce::Colours::black);
            const juce::PathStrokeType stroke ((pass == 0 ? 5.0f : 2.0f) * scale, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
            for (const auto* svg : svgPaths)
                g.strokePath (juce::Drawable::parseSVGPath (svg), stroke, t);
        }
    }
    return juce::MouseCursor (juce::ScaledImage (image, scale), mirrored ? juce::Point<int> (size - hotSpot.x, hotSpot.y) : hotSpot);
}

/** Over a lane's bottom edge (the lanes and the headers): drag up or down for the track's height. */
inline juce::MouseCursor heightCursor()
{
    return makeCursor ({ icon::separatorHorizontal }, { 12, 12 });
}

//==============================================================================
/** '1:05.250': minutes, seconds and milliseconds, the counter's and the ruler's format. */
inline juce::String timeText (double seconds)
{
    const auto ms = (juce::int64) std::floor (juce::jmax (0.0, seconds) * 1000.0 + 1.0e-6);
    const auto rest = ms % 60000;
    return juce::String (ms / 60000) + ":" + juce::String (rest / 1000).paddedLeft ('0', 2) + "."
         + juce::String (rest % 1000).paddedLeft ('0', 3);
}

/** The ruler's labelled step at this zoom: the first of 1 / 2 / 5 steps at least 100 px apart (10 s at the mock's 10 px a
    second, 5 s from 20). Unlabelled ticks and the lanes' fainter lines come at half of it. */
inline double majorStep (double pixelsPerSecond)
{
    static constexpr double steps[] = { 0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 15.0,
                                        30.0, 60.0, 120.0, 300.0, 600.0, 1200.0, 1800.0, 3600.0 };
    for (const auto step : steps)
        if (step * pixelsPerSecond >= 100.0)
            return step;
    return 7200.0;
}

/** A fade's gain over its length (0..1 -> 0..1), drawn as the fade's line. The same law the engine plays and exports
    (studio/StudioAudio.cpp: straight); change both together. */
inline float fadeGain (float u) noexcept { return juce::jlimit (0.0f, 1.0f, u); }

} // namespace gocue::livemix::studio::look
