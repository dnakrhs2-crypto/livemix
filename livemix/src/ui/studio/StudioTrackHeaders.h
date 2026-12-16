#pragma once

#include "StudioTimeline.h"

#include <functional>
#include <map>
#include <vector>

namespace gocue::livemix::studio
{

/** The track headers beside the lanes (190 px, scrolled with them; the 18 px corner above them sits beside the ruler):
    each track's colour, its name (a click selects the track for the edits, Ctrl+click adds or removes it, Shift+click
    takes the tracks between; a name too long for its box keeps its start and last word, the tooltip has it whole),
    ● record arm, I the mic's own ON/OFF, S solo, M mute, and the mic's raw input meter. A track's bottom edge drags
    its height, as in the lanes.
    A 합방 partner's track (gom 2026-12-16, its raw sound only): ● asks the partner for it - the dot turns red while it
    has not come yet, the button lights once it comes in, a click while asked for turns it off; a ● that cannot be
    asked for (the partner not in the 합방, or LiveMix to update) is dim and a click says why. */
class StudioTrackHeaders : public juce::Component, public juce::TooltipClient
{
public:
    StudioTrackHeaders (StudioController&, StudioTimeline&);
    ~StudioTrackHeaders() override;

    /** Why a partner's ● does nothing, or that the partner's raw sound did not come: the status line's warning. */
    std::function<void (const juce::String&)> onWarning;

    /** The partner mark's place for the design comparison (0 name, 1 colour strip, 2 the I button); removed once chosen. */
    static inline int partnerMarkForShots = 0;

    /** The window's timer (30 Hz): the meters, and an I switched in the main window meanwhile. */
    void tick();
    void contentChanged();

    /** The whole name under the mouse when its box shows it shortened; nothing elsewhere. */
    juce::String getTooltip() override;

    void paint (juce::Graphics&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void mouseMagnify (const juce::MouseEvent&, float scaleFactor) override;

private:
    enum class Part { none, name, record, input, solo, mute };
    struct Meter
    {
        juce::Uuid id;
        float db[2] { -100.0f, -100.0f };
        juce::uint32 clipUntil[2] { 0, 0 };
        int shown[2] { 0, 0 };                  // the painted heights
        bool clipShown[2] { false, false };
        bool on = false;                        // I as painted
    };

    static Part partAt (juce::Point<int>, int top) noexcept;
    /** The name's text box inside its frame: narrower on a partner's track, whose mark stands at its left. */
    static juce::Rectangle<int> nameTextBox (const Track&, int top);
    static juce::String shownName (const juce::String& name, int width);
    void partnerRecordClicked (const Track&);
    const Meter* meterFor (const juce::Uuid&) const noexcept;
    void selectTrack (int row, const juce::ModifierKeys&);
    /** Right-click (gom 2026-12-11 A안): 트랙 추가 ▸ the device inputs, and on a track 트랙 복제 and 트랙 삭제.
        row -1 = the empty area below the tracks (트랙 추가 only). */
    void showTrackMenu (int row, juce::Point<int> screenPosition);
    /** A track just added or duplicated: selected as a click on its name selects it, and scrolled into sight. */
    void selectAndReveal (const juce::Uuid&);
    void paintTrack (juce::Graphics&, const Track&, int row, int top, bool chosen);

    StudioController& controller;
    StudioTimeline& timeline;
    std::vector<Meter> meters;
    std::map<juce::Uuid, bool> partnerFailed;   // a partner's request already reported as failed
    double lastTick = 0.0;
    juce::MouseCursor heightCursor { look::heightCursor() };
    juce::Uuid heightTrack = juce::Uuid::null();   // the track, its height and the mouse's y when the drag began
    int heightFrom = 0;
    float heightFromY = 0.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioTrackHeaders)
};

} // namespace gocue::livemix::studio
