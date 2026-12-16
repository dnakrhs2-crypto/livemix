#include "StudioTrackHeaders.h"
#include "StudioText.h"

#include <algorithm>
#include <array>
#include <optional>

namespace gocue::livemix::studio
{
namespace
{
// the mock's header (rec_window.html .th), from the lane's top-left: a 17 px colour strip and its 1 px edge, the name box,
// the four buttons 9 px apart, the meter 4 px in from the right, top and bottom
constexpr int stripWidth = 17;
const juce::Rectangle<int> nameBox { 22, 3, 145, 20 };
constexpr int buttonX[] = { 27, 59, 91, 123 };   // ● I S M
constexpr int buttonY = 27, buttonWidth = 23, buttonHeight = 21;
constexpr int meterInset = 4, meterWidth = 13;
constexpr int menuDuplicate = 10000, menuDelete = 10001;   // above the input choices' ids (1 and up)

// DVW's meter: -60..0 dB, falling 20 dB a second; a peak at full scale marks the column for 3 s
constexpr float meterFloorDb = -60.0f, fallDbPerSecond = 20.0f, fullScale = 0.999f;
constexpr juce::uint32 clipHoldMs = 3000;

int meterPixels (float db, int columnHeight)
{
    return juce::roundToInt (juce::jlimit (0.0f, 1.0f, (db - meterFloorDb) / -meterFloorDb) * (float) columnHeight);
}

juce::Rectangle<int> buttonBox (int index, int top)
{
    return { buttonX[index], top + buttonY, buttonWidth, buttonHeight };
}

const juce::Path& partnerIcon()
{
    static const auto path = look::icon::path (look::icon::users);
    return path;
}

/** Why a partner's ● cannot be asked for (the status line's warning). */
juce::String partnerUnavailableText (PartnerStatus status, const juce::String& nickname)
{
    switch (status)
    {
        case PartnerStatus::checkingSupport:
            return trf ("{0} 님의 원음 지원 여부를 확인하는 중입니다.", nickname);
        case PartnerStatus::unsupportedLegacy:
        case PartnerStatus::updateRequired:
        case PartnerStatus::webUnsupported:
            return trf ("{0} 님이 LiveMix를 업데이트해야 원음을 녹음할 수 있습니다.", nickname);
        case PartnerStatus::hostUpdateRequired:
            return tr ("방장이 LiveMix를 업데이트해야 원음을 녹음할 수 있습니다.");
        default:
            return trf ("{0} 님이 지금 합방에 없습니다.", nickname);
    }
}

/** The mock's .tb: a dark edge rounded 2 px, a 1 px light ring inside it, a top-to-bottom gradient; ● is an 8 px dot,
    in 'dot' when given (a partner's ● asked for, its raw sound not come yet). 'icon24' stands in for the letter. */
void drawButton (juce::Graphics& g, juce::Rectangle<int> r, const look::ButtonLit* lit, const juce::String& letter, float alpha,
                 std::optional<juce::Colour> dot = std::nullopt, const juce::Path* icon24 = nullptr)
{
    using namespace look;
    if (alpha < 1.0f)
        g.beginTransparencyLayer (alpha);

    const auto box = r.toFloat();
    g.setColour (tbEdge);
    g.fillRoundedRectangle (box, 2.0f);
    const auto face = box.reduced (1.0f);
    g.setGradientFill (juce::ColourGradient (lit != nullptr ? lit->top : tbTop, 0.0f, face.getY(),
                                             lit != nullptr ? lit->bottom : tbBottom, 0.0f, face.getBottom(), false));
    g.fillRoundedRectangle (face, 1.0f);
    g.setColour (lit != nullptr ? lit->ring : tbRing);
    g.drawRoundedRectangle (face.reduced (0.5f), 1.0f, 1.0f);

    if (icon24 != nullptr)
    {
        icon::draw (g, *icon24, juce::Rectangle<float> (13.0f, 13.0f).withCentre (face.getCentre()),
                    lit != nullptr ? lit->text : tbText, false);
    }
    else if (letter.isEmpty())
    {
        g.setColour (dot ? *dot : (lit != nullptr ? lit->text : tbDot));
        g.fillEllipse (juce::Rectangle<float> (8.0f, 8.0f).withCentre (face.getCentre()));
    }
    else
    {
        g.setColour (lit != nullptr ? lit->text : tbText);
        g.setFont (latin (13.0f));
        g.drawText (letter, r, juce::Justification::centred, false);
    }

    if (alpha < 1.0f)
        g.endTransparencyLayer();
}
} // namespace

//==============================================================================
StudioTrackHeaders::StudioTrackHeaders (StudioController& c, StudioTimeline& t) : controller (c), timeline (t)
{
    timeline.onHeightHandleChanged = [this] { repaint(); };
    timeline.onEmptyAreaMenu = [this] (juce::Point<int> at) { showTrackMenu (-1, at); };
    setOpaque (true);
    setComponentID ("studio-headers");
}

StudioTrackHeaders::~StudioTrackHeaders()
{
    timeline.onHeightHandleChanged = {};
    timeline.onEmptyAreaMenu = {};
}

StudioTrackHeaders::Part StudioTrackHeaders::partAt (juce::Point<int> p, int top) noexcept
{
    static constexpr Part buttons[] = { Part::record, Part::input, Part::solo, Part::mute };
    const auto local = p.translated (0, -top);
    if (nameBox.contains (local))
        return Part::name;
    for (int i = 0; i < 4; ++i)
        if (buttonBox (i, 0).contains (local))
            return buttons[i];
    return Part::none;
}

juce::Rectangle<int> StudioTrackHeaders::nameTextBox (const Track& track, int top)
{
    auto box = nameBox.translated (0, top).reduced (5, 1);
    return track.partner && partnerMarkForShots == 0 ? box.withTrimmedLeft (15) : box;
}

juce::String StudioTrackHeaders::shownName (const juce::String& name, int width)
{
    // '메인 마이크 콘덴서 왼쪽' and '…오른쪽' must not both read '메인 마이크 콘덴서…'
    return text::middleText (look::latin (13.0f), name, width);
}

juce::String StudioTrackHeaders::getTooltip()
{
    const auto p = getMouseXYRelative();
    const int row = timeline.rowAt (p.y);
    if (row < 0 || partAt (p, timeline.laneTop (row)) != Part::name)
        return {};
    const auto& track = controller.getSession().tracks[(size_t) row];
    return shownName (track.name, nameTextBox (track, 0).getWidth()) != track.name.trim() ? track.name : juce::String();
}

const StudioTrackHeaders::Meter* StudioTrackHeaders::meterFor (const juce::Uuid& id) const noexcept
{
    for (const auto& m : meters)
        if (m.id == id)
            return &m;
    return nullptr;
}

//==============================================================================
void StudioTrackHeaders::tick()
{
    const auto now = juce::Time::getMillisecondCounterHiRes();
    const auto seconds = lastTick > 0.0 ? juce::jlimit (0.0, 0.25, (now - lastTick) * 0.001) : 0.0;
    lastTick = now;
    const auto ms = juce::Time::getMillisecondCounter();

    const auto& tracks = controller.getSession().tracks;
    std::vector<Meter> next;
    next.reserve (tracks.size());

    auto inputChannel = juce::Uuid::null();
    std::array<std::optional<float>, MixSession::maxDeviceChannels> devicePeaks;
    float peaks[2] {};
    for (int row = 0; row < (int) tracks.size(); ++row)
    {
        const auto& track = tracks[(size_t) row];
        const bool available = controller.hasRecordingInput (track);
        // Each meter read consumes a peak. Share a physical input's reading across mono and stereo rows too.
        if (available && track.kind() == TrackKind::deviceInput)
        {
            for (int side = 0; side < (track.stereo ? 2 : 1); ++side)
            {
                auto& peak = devicePeaks[(size_t) (track.deviceInputFirst + side)];
                if (! peak) peak = controller.readInputLevel (track.id, side);
                peaks[side] = *peak;
            }
        }
        else if (available && track.partner)   // the partner's raw sound only, while it comes in
        {
            for (int side = 0; side < (track.stereo ? 2 : 1); ++side)
                peaks[side] = controller.readInputLevel (track.id, side);
        }
        else if (track.hasChannel && inputChannel != track.channelId)
        {
            inputChannel = track.channelId;
            for (int side = 0; side < (track.stereo ? 2 : 1); ++side)
                peaks[side] = controller.readInputLevel (track.id, side);
        }
        const int meterColumnHeight = track.height - 2 - 2 * meterInset - 4;
        Meter m;
        if (const auto* old = meterFor (track.id))
            m = *old;
        m.id = track.id;

        bool changed = false;
        for (int side = 0; side < (track.stereo ? 2 : 1); ++side)
        {
            const float peak = available ? peaks[side] : 0.0f;
            m.db[side] = juce::jmax (juce::Decibels::gainToDecibels (peak, -100.0f), m.db[side] - fallDbPerSecond * (float) seconds);
            if (peak >= fullScale)
                m.clipUntil[side] = ms + clipHoldMs;

            const int height = meterPixels (m.db[side], meterColumnHeight);
            const bool clip = ms < m.clipUntil[side];
            changed = changed || height != m.shown[side] || clip != m.clipShown[side];
            m.shown[side] = height;
            m.clipShown[side] = clip;
        }

        const bool on = track.hasChannel && controller.isChannelOn (track.id);
        changed = changed || on != m.on;
        m.on = on;

        if (track.partner)
        {
            // a request that got no answer or was refused: said once; the ● keeps its red dot until turned off
            const auto state = controller.getPartnerState (track.id);
            const bool failed = state.armRequested && state.status == PartnerStatus::requestFailed;
            auto& said = partnerFailed[track.id];
            if (failed && ! said && onWarning)
                onWarning (trf ("{0} 님의 원음을 받지 못했습니다.", track.partner->nickname));
            said = failed;
        }

        if (changed)
            repaint (0, timeline.laneTop (row), getWidth(), track.height);
        next.push_back (m);
    }

    meters = std::move (next);
}

void StudioTrackHeaders::contentChanged()
{
    if (! heightTrack.isNull() && ! controller.getSession().findTrack (heightTrack))
        heightTrack = juce::Uuid::null();
    repaint();
}

//==============================================================================
void StudioTrackHeaders::paint (juce::Graphics& g)
{
    using namespace look;
    const int width = getWidth() - 1;   // the column's right edge line
    g.setColour (headerFace);
    g.fillRect (0, rulerHeight, width, getHeight() - rulerHeight);
    g.setColour (columnEdge);
    g.fillRect (width, 0, 1, getHeight());

    {
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (0, rulerHeight, width, getHeight() - rulerHeight);
        const auto area = g.getClipBounds();
        const auto& tracks = controller.getSession().tracks;
        const auto& chosen = controller.getSelection().tracks;

        for (int row = 0; row < (int) tracks.size(); ++row)
        {
            const auto& track = tracks[(size_t) row];
            const int top = timeline.laneTop (row);
            if (top + track.height <= area.getY() || top >= area.getBottom())
                continue;
            paintTrack (g, track, row, top, std::find (chosen.begin(), chosen.end(), track.id) != chosen.end());
        }
    }

    // the corner above the headers, beside the ruler
    g.setColour (cornerFace);
    g.fillRect (0, 0, width, rulerHeight - 1);
    g.setColour (cornerBottom);
    g.fillRect (0, rulerHeight - 1, width, 1);
}

void StudioTrackHeaders::paintTrack (juce::Graphics& g, const Track& track, int row, int top, bool chosen)
{
    using namespace look;
    const int width = getWidth() - 1, face = track.height - 2;

    g.setColour (row == timeline.getHeightHandle() ? rangeEdge : columnEdge);   // lit as in the lanes
    g.fillRect (0, top + face, width, 2);
    g.setColour (trackColour (row));
    g.fillRect (0, top, stripWidth, face);
    g.setColour (stripEdge);
    g.fillRect (stripWidth, top, 1, face);

    const auto name = nameBox.translated (0, top);
    g.setColour (nameFace);
    g.fillRect (name);
    g.setColour (chosen ? nameSelEdge : nameEdge);
    g.drawRect (name, 1);
    const auto textBox = nameTextBox (track, top);
    if (track.partner && partnerMarkForShots == 0)   // a partner's track: the people mark left of the nickname
        icon::draw (g, partnerIcon(), juce::Rectangle<float> ((float) name.getX() + 5.0f, (float) name.getY() + 3.0f, 14.0f, 14.0f),
                    chosen ? nameSelText : captionText, false);
    if (track.partner && partnerMarkForShots == 1)
        icon::draw (g, partnerIcon(), juce::Rectangle<float> (2.0f, (float) top + 4.0f, 13.0f, 13.0f), tbText, false);
    g.setColour (chosen ? nameSelText : nameText);
    g.setFont (latin (13.0f));
    g.drawText (shownName (track.name, textBox.getWidth()), textBox, juce::Justification::centred, false);

    // A physical input can record when available. Only a connected mixer channel has an I switch. A partner's ● lights
    // once its raw sound comes in; asked for and not come yet, its dot is the lit ●'s red.
    const auto partner = track.partner ? controller.getPartnerState (track.id) : PartnerTrackState {};
    const bool waiting = track.partner && partner.armRequested && ! partner.armed;
    drawButton (g, buttonBox (0, top), track.recArm ? &litRecord : nullptr, {}, controller.hasRecordingInput (track) ? 1.0f : 0.35f,
                waiting ? std::optional<juce::Colour> (litRecord.top) : std::nullopt);
    if (track.partner && partnerMarkForShots == 2)
        drawButton (g, buttonBox (1, top), nullptr, {}, partner.participantId != 0 ? 1.0f : 0.35f, std::nullopt, &partnerIcon());
    else
        drawButton (g, buttonBox (1, top), controller.isChannelOn (track.id) ? &litInput : nullptr, "I", track.hasChannel ? 1.0f : 0.35f);
    drawButton (g, buttonBox (2, top), track.solo ? &litSolo : nullptr, "S", 1.0f);
    drawButton (g, buttonBox (3, top), track.mute ? &litMute : nullptr, "M", 1.0f);

    // the raw input meter: one column, or L and R a pixel apart
    const juce::Rectangle<int> meter (width - meterInset - meterWidth, top + meterInset, meterWidth, face - 2 * meterInset);
    g.setColour (meterFace);
    g.fillRect (meter);
    g.setColour (meterEdge);
    g.drawRect (meter, 1);

    const auto* levels = meterFor (track.id);
    const auto columns = meter.reduced (2);
    const int count = track.stereo ? 2 : 1, columnWidth = (columns.getWidth() - (count - 1)) / count;
    for (int k = 0; k < count; ++k)
    {
        const juce::Rectangle<int> column (columns.getX() + k * (columnWidth + 1), columns.getY(), columnWidth, columns.getHeight());
        g.setColour (meterColumn);
        g.fillRect (column);
        if (levels == nullptr)
            continue;
        if (const int pixels = meterPixels (levels->db[k], column.getHeight()); pixels > 0)
        {
            g.setColour (meterFill);
            g.fillRect (column.withTrimmedTop (column.getHeight() - pixels));
        }
        if (levels->clipShown[k])
        {
            g.setColour (meterClip);
            g.fillRect (column.withHeight (3));
        }
    }
}

//==============================================================================
void StudioTrackHeaders::selectTrack (int row, const juce::ModifierKeys& mods)
{
    const auto& tracks = controller.getSession().tracks;
    auto selection = controller.getSelection();
    const auto has = [&selection] (const juce::Uuid& id)
    {
        return std::find (selection.tracks.begin(), selection.tracks.end(), id) != selection.tracks.end();
    };

    std::vector<juce::Uuid> chosen;   // top to bottom
    if (mods.isCtrlDown() || mods.isCommandDown())
    {
        const auto clicked = tracks[(size_t) row].id;
        for (const auto& t : tracks)
            if (t.id == clicked ? ! has (clicked) : has (t.id))
                chosen.push_back (t.id);
        if (chosen.empty())
            return;   // the edits always have a track
    }
    else if (mods.isShiftDown() && ! selection.tracks.empty())
    {
        int first = row, last = row;
        for (int r = 0; r < (int) tracks.size(); ++r)
            if (has (tracks[(size_t) r].id))
            {
                first = juce::jmin (first, r);
                last = juce::jmax (last, r);
            }
        for (int r = first; r <= last; ++r)
            chosen.push_back (tracks[(size_t) r].id);
    }
    else
    {
        chosen.push_back (tracks[(size_t) row].id);
    }

    selection.tracks = std::move (chosen);
    controller.setSelection (selection);
}

void StudioTrackHeaders::mouseMove (const juce::MouseEvent& e)
{
    const int edge = timeline.heightRowAt (e.y);
    setMouseCursor (edge >= 0 ? heightCursor : juce::MouseCursor::NormalCursor);
    timeline.setHeightHandle (edge);
}

void StudioTrackHeaders::mouseExit (const juce::MouseEvent&)
{
    if (heightTrack.isNull())
        timeline.setHeightHandle (-1);
}

void StudioTrackHeaders::mouseDrag (const juce::MouseEvent& e)
{
    if (! heightTrack.isNull())
        controller.setTrackHeight (heightTrack, heightFrom + juce::roundToInt (e.position.y - heightFromY));
}

void StudioTrackHeaders::mouseUp (const juce::MouseEvent& e)
{
    heightTrack = juce::Uuid::null();
    mouseMove (e);
}

void StudioTrackHeaders::mouseDown (const juce::MouseEvent& e)
{
    heightTrack = juce::Uuid::null();
    if (e.mods.isPopupMenu())
    {
        if (e.y >= look::rulerHeight)   // the corner beside the ruler has no menu
            showTrackMenu (timeline.rowAt (e.y), e.getScreenPosition());
        return;
    }
    if (const int edge = timeline.heightRowAt (e.y); edge >= 0)
    {
        const auto& track = controller.getSession().tracks[(size_t) edge];
        heightTrack = track.id;
        heightFrom = track.height;
        heightFromY = e.position.y;
        timeline.setHeightHandle (edge);
        return;
    }

    const int row = timeline.rowAt (e.y);
    if (row < 0)
        return;

    const auto& track = controller.getSession().tracks[(size_t) row];
    const auto id = track.id;
    switch (partAt (e.getPosition(), timeline.laneTop (row)))
    {
        case Part::name:
            selectTrack (row, e.mods);
            break;
        case Part::record:
            if (track.partner)
                partnerRecordClicked (track);
            else if (controller.hasRecordingInput (track) && ! controller.isRecording())
                controller.setRecArm (id, ! track.recArm);
            break;
        case Part::input:
            if (track.hasChannel)
                controller.toggleChannelOn (id);
            break;
        case Part::solo:
            controller.setSolo (id, ! track.solo);
            break;
        case Part::mute:
            controller.setMute (id, ! track.mute);
            break;
        case Part::none:
            break;
    }
}

void StudioTrackHeaders::partnerRecordClicked (const Track& track)
{
    if (controller.isRecording())
        return;   // as a mic's ●: held while a take runs
    const auto state = controller.getPartnerState (track.id);
    if (state.armRequested)
        controller.setRecArm (track.id, false);   // asked for, coming in or failed: off
    else if (state.canArm)
        controller.setRecArm (track.id, true);
    else if (onWarning)
        onWarning (partnerUnavailableText (state.status, track.partner->nickname));
}

void StudioTrackHeaders::showTrackMenu (int row, juce::Point<int> screenPosition)
{
    const auto& tracks = controller.getSession().tracks;
    const auto trackId = juce::isPositiveAndBelow (row, (int) tracks.size()) ? tracks[(size_t) row].id : juce::Uuid::null();

    // the channel card's input list, mono then the stereo pairs; the mic channels on an input stand at its right
    const auto choices = controller.getInputChoices();
    juce::PopupMenu inputs;
    for (size_t i = 0; i < choices.size(); ++i)
    {
        const auto& choice = choices[i];
        if (i == 0 || choice.stereo != choices[i - 1].stereo)
        {
            if (i > 0)
                inputs.addSeparator();
            inputs.addSectionHeader (choice.stereo ? tr ("스테레오") : tr ("모노"));
        }
        juce::PopupMenu::Item item (choice.label);
        item.setID ((int) i + 1);
        item.shortcutKeyDescription = choice.channelNames.joinIntoString (", ");
        inputs.addItem (std::move (item));
    }

    juce::PopupMenu menu;
    menu.addSubMenu (tr ("트랙 추가"), inputs, controller.canAddInputTrack() && ! choices.empty());
    if (! trackId.isNull())
    {
        menu.addItem (juce::PopupMenu::Item (tr ("트랙 복제")).setID (menuDuplicate).setEnabled (controller.canDuplicateTrack (trackId)));
        menu.addSeparator();
        menu.addItem (juce::PopupMenu::Item (tr ("트랙 삭제")).setID (menuDelete).setEnabled (controller.canDeleteTrack (trackId)));
    }

    juce::Component::SafePointer<StudioTrackHeaders> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea ({ screenPosition.x, screenPosition.y, 1, 1 }).withDeletionCheck (*this),
                        [safe, trackId, choices] (int result)
    {
        if (safe == nullptr || result == 0)
            return;
        auto& c = safe->controller;
        if (result == menuDuplicate)
            safe->selectAndReveal (c.duplicateTrack (trackId));
        else if (result == menuDelete)
            c.deleteTrack (trackId);
        else if (juce::isPositiveAndNotGreaterThan (result, (int) choices.size()))
            safe->selectAndReveal (c.addInputTrack (choices[(size_t) result - 1].first, choices[(size_t) result - 1].stereo));
    });
}

void StudioTrackHeaders::selectAndReveal (const juce::Uuid& id)
{
    const auto& tracks = controller.getSession().tracks;
    const auto it = std::find_if (tracks.begin(), tracks.end(), [&id] (const Track& t) { return t.id == id; });
    if (id.isNull() || it == tracks.end())
        return;
    const int row = (int) std::distance (tracks.begin(), it);
    selectTrack (row, {});

    // into sight below the ruler; a track taller than the lanes shows its top
    const int top = timeline.laneTop (row), bottom = timeline.laneTop (row + 1);
    const int viewTop = look::rulerHeight, viewBottom = viewTop + timeline.lanesHeight();
    if (bottom > viewBottom)
        timeline.setScrollY (timeline.getScrollY() + juce::jmin (bottom - viewBottom, top - viewTop));
    else if (top < viewTop)
        timeline.setScrollY (timeline.getScrollY() - (viewTop - top));
}

void StudioTrackHeaders::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    timeline.wheel (e, w, std::nullopt);
}

void StudioTrackHeaders::mouseMagnify (const juce::MouseEvent&, float scaleFactor)
{
    timeline.zoom (scaleFactor);
}

} // namespace gocue::livemix::studio
