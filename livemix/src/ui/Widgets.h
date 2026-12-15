#pragma once

#include "GlobalHotkeys.h"
#include "Localisation.h"
#include "LiveMixPalette.h"
#include "MixEngine.h"
#include "ui/UiUtils.h"   // ko()

#include <juce_gui_basics/juce_gui_basics.h>

#include <optional>

namespace gocue::livemix
{

inline juce::Font captionFont() { return juce::Font (juce::FontOptions (pt (12.5f), juce::Font::bold)); }
inline juce::Font bodyFont (float size = 14.5f) { return juce::Font (juce::FontOptions (pt (size))); }

inline juce::String ellipsisedText (const juce::Font& font, const juce::String& text, int width)
{
    if (juce::GlyphArrangement::getStringWidthInt (font, text) <= width) return text;
    auto shortened = text;
    const auto dots = ko ("…");
    while (shortened.isNotEmpty() && juce::GlyphArrangement::getStringWidthInt (font, shortened + dots) > width)
        shortened = shortened.dropLastCharacters (1);
    return shortened + dots;
}

/** The shaped text at the label's actual font, rounded up, with its borders and a little breathing room. */
inline int labelWidthForText (const juce::Label& label, const juce::String& text)
{
    return juce::GlyphArrangement::getStringWidthInt (label.getFont(), text) + label.getBorderSize().getLeftAndRight() + 4;
}

/** A caption's column: its width on the Korean screen, or what the text of another language needs when that is
    longer ('Input', 'Main output', 'Group OFF'). Korean rows stay exactly where they were. */
inline int captionWidth (const juce::Label& label, int korean)
{
    if (currentLanguage() == Language::ko) return korean;
    const int text = juce::GlyphArrangement::getStringWidthInt (label.getFont(), label.getText()) + label.getBorderSize().getLeftAndRight();
    return text <= korean ? korean : text + 4;
}

/** The same for a text button ('Delete this FX'), at the height it is placed with. */
inline int textButtonWidth (juce::TextButton& button, int korean, int height)
{
    if (currentLanguage() == Language::ko) return korean;
    const auto font = button.getLookAndFeel().getTextButtonFont (button, height);
    return juce::jmax (korean, juce::GlyphArrangement::getStringWidthInt (font, button.getButtonText()) + 24);
}

/** And for a tick box ('Remember on this PC'): LiveMixLookAndFeel::drawToggleButton's tick, then the text in its size. */
inline int tickBoxWidth (const juce::ToggleButton& button, int korean, int height)
{
    if (currentLanguage() == Language::ko) return korean;
    const float size = juce::jmin (pt (15.0f), (float) height * 0.75f);
    return juce::jmax (korean, juce::GlyphArrangement::getStringWidthInt (juce::Font (juce::FontOptions (size)), button.getButtonText())
                                   + juce::roundToInt (size * 1.1f) + 12);
}

/** An alert's text box takes the keyboard once the window is up (typing replaces the suggested text). */
inline void focusAlertTextEditor (juce::AlertWindow& alert, const juce::String& name)
{
    juce::Component::SafePointer<juce::TextEditor> editor (alert.getTextEditor (name));
    juce::MessageManager::callAsync ([editor]
    {
        if (editor != nullptr)
        {
            editor->grabKeyboardFocus();
            editor->selectAll();
        }
    });
}
inline juce::Font titleFont (float size = 17.0f) { return juce::Font (juce::FontOptions (pt (size), juce::Font::bold)); }

inline void styleCaption (juce::Label& label, const juce::String& text)
{
    label.setText (text, juce::dontSendNotification);
    label.setFont (captionFont());
    label.setColour (juce::Label::textColourId, Palette::dimText);
    label.setJustificationType (juce::Justification::centredLeft);
    label.setMinimumHorizontalScale (1.0f);
}

/** A bipolar fader: dragging within five percent of centre snaps to it; a double-click resets it. */
class PanSlider : public juce::Slider
{
public:
    PanSlider()
    {
        setName (tr ("팬"));
        setSliderStyle (juce::Slider::LinearHorizontal);
        setRange (-1.0, 1.0, 0.01);
        setTextBoxStyle (juce::Slider::NoTextBox, true, 0, 0);
        setDoubleClickReturnValue (true, 0.0);
        setWantsKeyboardFocus (false);
        setScrollWheelEnabled (false);   // the wheel scrolls the cards
        textFromValueFunction = [] (double value)
        {
            const int percent = (int) std::lround (std::abs (value) * 100.0);
            return percent == 0 ? juce::String ("C") : juce::String (value < 0.0 ? "L" : "R") + juce::String (percent);
        };
    }

    double snapValue (double attempted, DragMode) override { return std::abs (attempted) <= 0.05 ? 0.0 : attempted; }
};

/** A horizontal peak meter with hold and decay, fed from MixEngine::Meter values (max since the last read). */
class MeterBar : public juce::Component
{
public:
    explicit MeterBar (bool stereoBars = false) : stereo (stereoBars) {}

    void reset()
    {
        for (int row = 0; row < 2; ++row)
        {
            display[row] = hold[row] = 0.0f;
            holdTicks[row] = 0;
        }
        repaint();
    }

    void push (MixEngine::Meter m, bool paint = true)
    {
        const auto mono = juce::jmax (m.left, m.right);
        push (0, stereo ? m.left : mono);
        push (1, stereo ? m.right : mono);

        if (paint)
            repaint();   // an off-screen meter keeps its hold and decay moving without painting
    }

    void setStereo (bool shouldBeStereo) { stereo = shouldBeStereo; repaint(); }

    void paint (juce::Graphics& g) override
    {
        const int rows = stereo ? 2 : 1;
        auto area = getLocalBounds();
        const bool showScale = getHeight() >= 40 && getWidth() >= 160;   // a small meter (a folded master) has no room for the labels
        const int scaleH = showScale ? 12 : 0;
        auto bars = area.removeFromTop (juce::jmax (0, area.getHeight() - scaleH));
        const int gap = 4;
        const int barH = juce::jmax (4, (bars.getHeight() - gap * (rows - 1)) / rows);

        for (int r = 0; r < rows; ++r)
        {
            auto bar = juce::Rectangle<int> (bars.getX(), bars.getY() + r * (barH + gap), bars.getWidth(), barH).toFloat();
            g.setColour (Palette::meterBg);
            g.fillRoundedRectangle (bar, barH * 0.5f);

            const float level = juce::jlimit (0.0f, 1.0f, position (display[r]));

            if (level > 0.001f)
            {
                juce::ColourGradient grad (Palette::meterGreen, bar.getX(), 0.0f, Palette::meterRed, bar.getRight(), 0.0f, false);
                grad.addColour (0.6, Palette::meterGreen);
                grad.addColour (0.8, Palette::meterYellow);
                g.setGradientFill (grad);
                g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * level), barH * 0.5f);
            }

            const float peak = juce::jlimit (0.0f, 1.0f, position (hold[r]));

            if (peak > 0.001f)
            {
                g.setColour (juce::Colours::white.withAlpha (0.9f));
                g.fillRect (juce::Rectangle<float> (bar.getX() + bar.getWidth() * peak - 1.0f, bar.getY(), 2.0f, bar.getHeight()));
            }
        }

        if (! showScale)
            return;

        g.setColour (Palette::dimText);
        g.setFont (juce::Font (juce::FontOptions (pt (10.5f))));
        const char* marks[] = { "-40", "-20", "-10", "-6", "0" };
        const float dbs[] = { -40.0f, -20.0f, -10.0f, -6.0f, 0.0f };

        for (int i = 0; i < 5; ++i)
        {
            const float x = area.getX() + area.getWidth() * position (juce::Decibels::decibelsToGain (dbs[i]));
            const auto justification = i == 0 ? juce::Justification::centredLeft : i == 4 ? juce::Justification::centredRight : juce::Justification::centred;
            const int boxX = i == 0 ? 0 : i == 4 ? getWidth() - 32 : (int) x - 16;
            g.drawText (marks[i], juce::Rectangle<int> (boxX, area.getY(), 32, scaleH), justification, false);
        }
    }

private:
    static float position (float gain)
    {
        // -40 dB at the left edge, 0 dB at the right
        const float db = juce::Decibels::gainToDecibels (gain, -60.0f);
        return juce::jlimit (0.0f, 1.0f, (db + 40.0f) / 40.0f);
    }

    void push (int row, float value)
    {
        display[row] = juce::jmax (value, display[row] * 0.82f);   // ~ -6 dB per 30 Hz tick: a smooth fall

        if (value >= hold[row])
        {
            hold[row] = value;
            holdTicks[row] = 45;   // 1.5 s at 30 Hz
        }
        else if (--holdTicks[row] <= 0)
            hold[row] = juce::jmax (value, hold[row] * 0.9f);
    }

    bool stereo;
    float display[2] = { 0.0f, 0.0f }, hold[2] = { 0.0f, 0.0f };
    int holdTicks[2] = { 0, 0 };
};

/** The mic ON/OFF button: a lamp that lights up, big text. */
class LampButton : public juce::Button
{
public:
    LampButton() : juce::Button ("mic")
    {
        setClickingTogglesState (false);
        setWantsKeyboardFocus (false);
    }

    void setOn (bool shouldBeOn)
    {
        if (on != shouldBeOn)
        {
            on = shouldBeOn;
            repaint();
        }
    }

    bool isOn() const noexcept { return on; }

    /** What it reads ON / OFF / muted by its group: a mic's by default, an FX's in the FX drawer. */
    void setTexts (const juce::String& onText, const juce::String& offText, const juce::String& mutedText)
    {
        textOn = onText;
        textOff = offText;
        textMuted = mutedText;
        repaint();
    }

    /** What it reads while muted: by its group, or by the top bar's switch for all of its kind. */
    void setMutedText (const juce::String& reading)
    {
        if (textMuted != reading)
        {
            textMuted = reading;
            repaint();
        }
    }

    /** Muted by the mic mute group: drawn red, whatever the switch says (the switch is kept). */
    void setMuted (bool shouldBeMuted)
    {
        if (muted != shouldBeMuted)
        {
            muted = shouldBeMuted;
            repaint();
        }
    }

    void paintButton (juce::Graphics& g, bool isMouseOverButton, bool isButtonDown) override
    {
        auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        auto fill = Palette::card2;

        if (isButtonDown)
            fill = fill.darker (0.15f);
        else if (isMouseOverButton)
            fill = fill.brighter (0.08f);

        g.setColour (fill);
        g.fillRoundedRectangle (bounds, 11.0f);
        g.setColour (muted ? Palette::danger : on ? Palette::lampOn : Palette::line);
        g.drawRoundedRectangle (bounds, 11.0f, muted ? 2.0f : 1.0f);

        if (muted)
        {
            const float lampR = 8.0f;
            const juce::Point<float> centre (bounds.getX() + 18.0f, bounds.getCentreY());
            g.setColour (Palette::danger);
            g.fillEllipse (juce::Rectangle<float> (lampR * 2.0f, lampR * 2.0f).withCentre (centre));
            auto textArea = getLocalBounds().withTrimmedLeft (36);

            // the switch under the mute: OFF shows at the right, so a click while muted is seen (it flips the switch,
            // the mute stays) and nobody finds a mic off only after releasing the mute
            if (! on)
            {
                g.setColour (Palette::dimText);
                g.setFont (juce::Font (juce::FontOptions (pt (11.0f), juce::Font::bold)));
                g.drawText ("OFF", textArea.removeFromRight (40).withTrimmedRight (10), juce::Justification::centredRight, false);
            }

            g.setColour (Palette::danger);
            g.setFont (juce::Font (juce::FontOptions (pt (15.0f), juce::Font::bold)));
            g.drawFittedText (textMuted, textArea, juce::Justification::centredLeft, 1, 0.85f);   // beside OFF in a narrow card
            return;
        }

        const float lampR = 8.0f;
        const juce::Point<float> centre (bounds.getX() + 18.0f, bounds.getCentreY());

        if (on)
        {
            g.setColour (Palette::lampOn.withAlpha (0.35f));
            g.fillEllipse (juce::Rectangle<float> (lampR * 3.0f, lampR * 3.0f).withCentre (centre));
        }

        g.setColour (on ? Palette::lampOn : Palette::lampOff);
        g.fillEllipse (juce::Rectangle<float> (lampR * 2.0f, lampR * 2.0f).withCentre (centre));

        g.setColour (on ? Palette::text : Palette::dimText);
        g.setFont (juce::Font (juce::FontOptions (pt (15.0f), juce::Font::bold)));
        g.drawText (on ? textOn : textOff, getLocalBounds().withTrimmedLeft (36), juce::Justification::centredLeft, false);
    }

private:
    bool on = true, muted = false;
    juce::String textOn { tr ("마이크 ON") }, textOff { tr ("마이크 OFF") }, textMuted { tr ("뮤트그룹 - 뮤트 중") };
};

/** A window's bounds (its inside, the native frame not counted) for 'size': centred on 'centre' with the frame inside
    'screen' less 12 px a side, shrunk to that room on a smaller screen. centreAroundComponent places the inside alone,
    so a tall window's title bar went above a 1366x768 or 1080p-at-150% screen (design check 10/30). */
inline juce::Rectangle<int> placeWithFrame (juce::Point<int> size, juce::Point<int> centre, juce::Rectangle<int> screen,
                                             juce::BorderSize<int> frame)
{
    const auto room = screen.reduced (12);
    const int w = juce::jmax (1, juce::jmin (size.x, room.getWidth() - frame.getLeftAndRight()));
    const int h = juce::jmax (1, juce::jmin (size.y, room.getHeight() - frame.getTopAndBottom()));
    return frame.subtractedFrom (frame.addedTo (juce::Rectangle<int> (w, h)).withCentre (centre).constrainedWithin (room));
}

/** 마이크 뮤트 / FX 뮤트 (the top bar): filled red while all of its kind is muted (the toggle state), a red edge and
    red text while only its mute group is (partial, the way a muted mic's lamp shows its group), plain otherwise.
    모니터링 끄기 is one too: filled red while the monitor is silent (never partial). */
class MuteSwitch : public juce::TextButton
{
public:
    MuteSwitch()
    {
        setClickingTogglesState (false);
        setWantsKeyboardFocus (false);
        setColour (juce::TextButton::buttonOnColourId, Palette::dangerFill);
        setColour (juce::TextButton::textColourOnId, juce::Colours::white);
    }

    void setPartial (bool shouldBePartial)
    {
        if (partial != shouldBePartial)
        {
            partial = shouldBePartial;
            setColour (juce::TextButton::textColourOffId, partial ? Palette::danger : Palette::text);
            repaint();
        }
    }

    bool isPartial() const noexcept { return partial; }

    void paintButton (juce::Graphics& g, bool isMouseOverButton, bool isButtonDown) override
    {
        juce::TextButton::paintButton (g, isMouseOverButton, isButtonDown);

        if (partial && ! getToggleState())
        {
            g.setColour (Palette::danger);
            g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (1.0f), Palette::controlRadius, 2.0f);
        }
    }

private:
    bool partial = false;
};

/** A toggle chip (마스터 / 직접 출력): outlined in the accent colour when on. */
class Chip : public juce::TextButton
{
public:
    Chip() : Chip (juce::String()) {}
    explicit Chip (const juce::String& text) : juce::TextButton (text)
    {
        setClickingTogglesState (true);
        setWantsKeyboardFocus (false);
    }

    void paintButton (juce::Graphics& g, bool isMouseOverButton, bool isButtonDown) override
    {
        auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        auto fill = Palette::card2;

        if (isButtonDown)
            fill = fill.darker (0.15f);
        else if (isMouseOverButton)
            fill = fill.brighter (0.08f);

        g.setColour (fill);
        g.fillRoundedRectangle (bounds, Palette::controlRadius);
        g.setColour (getToggleState() ? Palette::accent : Palette::line);
        g.drawRoundedRectangle (bounds, Palette::controlRadius, getToggleState() ? 2.0f : 1.0f);
        g.setColour (getToggleState() ? Palette::text : Palette::dimText);
        g.setFont (juce::Font (juce::FontOptions (pt (13.0f), juce::Font::bold)));
        g.drawText (getButtonText(), getLocalBounds(), juce::Justification::centred, false);
    }
};

/** One line at the label's font; a text too wide for that line takes two lines - at a smaller font if one is given - broken
    between words (2026-10-30: the cards and the chain drawer cut '보컬 리버브', 'Waves Tune Real-Time Stereo' to '...', and
    JUCE's own breaking split Korean words: '보컬 리 / 버브'). The label must be tall enough for two lines; the letters are
    never squeezed. */
class TwoLineLabel : public juce::Label
{
public:
    TwoLineLabel() { setMinimumHorizontalScale (1.0f); }

    void setFonts (const juce::Font& oneLine, std::optional<juce::Font> twoLines)
    {
        lineFont = oneLine;
        smallFont = std::move (twoLines);
        fitFont();
    }

    /** The one-line font: what the width of the whole text is measured with. */
    const juce::Font& getLineFont() const noexcept { return lineFont; }

    /** Two lines broken between words ('보컬 / 리버브'), the second ending in '…' if it is still too wide. Empty when the
        text fits one line, is one word, or starts with a word wider than a line (JUCE's own breaking then). */
    static juce::String wordLines (const juce::Font& font, const juce::String& text, int width)
    {
        if (juce::GlyphArrangement::getStringWidthInt (font, text) <= width)
            return {};

        auto words = juce::StringArray::fromTokens (text, " ", {});
        words.removeEmptyStrings();
        juce::String first;
        int next = 0;
        for (; next < words.size(); ++next)
        {
            const auto longer = first.isEmpty() ? words[next] : first + " " + words[next];
            if (juce::GlyphArrangement::getStringWidthInt (font, longer) > width)
                break;
            first = longer;
        }

        if (first.isEmpty() || next >= words.size())
            return {};
        return first + "\n" + ellipsisedText (font, words.joinIntoString (" ", next), width);
    }

    /** What the label draws: its text, or the two word lines where the text takes two. */
    juce::String getShownText() const
    {
        const auto area = getBorderSize().subtractedFrom (getLocalBounds());
        if (isBeingEdited() || (float) area.getHeight() < 2.0f * getFont().getHeight())
            return getText();
        const auto lines = wordLines (getFont(), getText(), area.getWidth());
        return lines.isEmpty() ? getText() : lines;
    }

    void paint (juce::Graphics& g) override
    {
        const auto shown = getShownText();
        if (shown == getText())
        {
            juce::Label::paint (g);
            return;
        }

        // the look-and-feel's label (LookAndFeel_V2::drawLabel), with the lines broken where getShownText() breaks them
        g.fillAll (findColour (backgroundColourId));
        const auto alpha = isEnabled() ? 1.0f : 0.5f;
        g.setColour (findColour (textColourId).withMultipliedAlpha (alpha));
        g.setFont (getFont());
        g.drawFittedText (shown, getBorderSize().subtractedFrom (getLocalBounds()), getJustificationType(), 2, 1.0f);
        g.setColour (findColour (outlineColourId).withMultipliedAlpha (alpha));
        g.drawRect (getLocalBounds());
    }

    void resized() override
    {
        juce::Label::resized();
        fitFont();
    }

protected:
    void textWasChanged() override
    {
        juce::Label::textWasChanged();
        fitFont();
    }

private:
    void fitFont()
    {
        const auto width = getBorderSize().subtractedFrom (getLocalBounds()).getWidth();
        const bool twoLines = smallFont.has_value() && juce::GlyphArrangement::getStringWidthInt (lineFont, getText()) > width;
        const auto& wanted = twoLines ? *smallFont : lineFont;
        if (! (getFont() == wanted))
            setFont (wanted);
    }

    juce::Font lineFont { bodyFont() };
    std::optional<juce::Font> smallFont;
};

/** A name that edits itself on a double click (Enter commits, Esc cancels). */
class NameLabel : public TwoLineLabel
{
public:
    NameLabel()
    {
        setFonts (font, std::nullopt);
        setEditable (false, true, false);
        setMinimumHorizontalScale (1.0f);
        setColour (juce::Label::textColourId, Palette::text);
        setTooltip (tr ("더블클릭해서 이름 바꾸기"));
    }

    std::function<void (const juce::String&)> onRenamed;
    /** The editor opened / closed (committed or not): a row that makes room for it lays out again. */
    std::function<void()> onEditorShown, onEditorHidden;

    /** A smaller name (a send row): the label and its editor both. */
    void setNameFont (const juce::Font& f)
    {
        font = f;
        setFonts (f, twoLineFont);
    }

    /** A long name may take two lines at this smaller font (a send row: its label is tall enough). The editor keeps
        the one-line font. */
    void setTwoLineFont (const juce::Font& f)
    {
        twoLineFont = f;
        setFonts (font, f);
    }

    void textWasEdited() override
    {
        if (onRenamed)
            onRenamed (getText().trim());
    }

    juce::TextEditor* createEditorComponent() override
    {
        auto* textEditor = juce::Label::createEditorComponent();
        textEditor->setFont (font);
        textEditor->setSelectAllWhenFocused (true);
        return textEditor;
    }

    void editorShown (juce::TextEditor* textEditor) override
    {
        juce::Label::editorShown (textEditor);

        if (onEditorShown)
            onEditorShown();
    }

    void editorAboutToBeHidden (juce::TextEditor* textEditor) override
    {
        juce::Label::editorAboutToBeHidden (textEditor);

        if (onEditorHidden)
            onEditorHidden();
    }

private:
    juce::Font font { titleFont() };
    std::optional<juce::Font> twoLineFont;
};

/** A button that also tells of a double-click (an FX tab: a click selects, a double-click renames). It is reported
    from mouseUp, before the click itself: the click may rebuild the button (a refresh), after which JUCE would not
    deliver mouseDoubleClick to it. The callback should defer its work (callAsync) for the same reason. */
class DoubleClickButton : public juce::TextButton
{
public:
    using juce::TextButton::TextButton;
    std::function<void()> onDoubleClick;

    void mouseUp (const juce::MouseEvent& e) override
    {
        if (e.getNumberOfClicks() >= 2 && ! e.mods.isPopupMenu() && onDoubleClick && contains (e.getPosition()))
            onDoubleClick();

        juce::TextButton::mouseUp (e);
    }
};

/** A label that tells of a double-click (the FX badge on a send row: it opens the name's editor). */
class DoubleClickLabel : public juce::Label
{
public:
    std::function<void()> onDoubleClick;

    void mouseUp (const juce::MouseEvent& e) override
    {
        if (e.getNumberOfClicks() >= 2 && ! e.mods.isPopupMenu() && onDoubleClick && contains (e.getPosition()))
            onDoubleClick();

        juce::Label::mouseUp (e);
    }
};

/** A numbered chip in a mic or aux card's chain summary: click opens the plugin's window. */
struct ChainChip : public juce::TextButton
{
    ChainChip (int idx, const juce::String& text, bool bypassed) : juce::TextButton (text), index (idx), off (bypassed)
    {
        setWantsKeyboardFocus (false);
    }

    void paintButton (juce::Graphics& g, bool isMouseOverButton, bool) override
    {
        auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (isMouseOverButton ? Palette::slotBg.brighter (0.08f) : Palette::slotBg);
        g.fillRoundedRectangle (bounds, Palette::controlRadius);
        g.setColour (Palette::slotLine);
        g.drawRoundedRectangle (bounds, Palette::controlRadius, 1.0f);

        auto idx = getLocalBounds().reduced (6, 0).removeFromLeft (20).toFloat().withSizeKeepingCentre (20.0f, 20.0f);
        g.setColour (off ? Palette::lampOff : Palette::accent);
        g.fillRoundedRectangle (idx, 6.0f);
        g.setColour (juce::Colours::white);
        g.setFont (juce::Font (juce::FontOptions (pt (12.0f), juce::Font::bold)));
        g.drawText (juce::String (index + 1), idx.toNearestInt(), juce::Justification::centred, false);

        g.setColour (off ? Palette::dimText : Palette::text);
        g.setFont (juce::Font (juce::FontOptions (pt (13.5f), juce::Font::bold)));
        g.drawText (getButtonText(), getLocalBounds().withTrimmedLeft (32).withTrimmedRight (8), juce::Justification::centredLeft, true);
    }

    int index;
    bool off;
};

/** The plugin chips of a chain: each as wide as its text (within limits), flowing left to right and wrapping.
    The rows they take are counted by the same flow that places them - a count guessed from the number of chips is
    wrong as soon as two wide chips no longer fit side by side. */
namespace ChipFlow
{
    constexpr int height = 32, gap = 6, rowStep = height + gap, minWidth = 110;

    inline juce::Font font() { return juce::Font (juce::FontOptions (pt (13.5f), juce::Font::bold)); }

    /** One chip's width: its text plus 'padding', at least minWidth, at most 'available' (when that is wider). */
    inline int width (const juce::String& text, int padding, int available)
    {
        const int wanted = padding + juce::roundToInt (juce::GlyphArrangement::getStringWidth (font(), text));
        const int lo = juce::jmax (1, juce::jmin (minWidth, available));   // a sliver of a column: chips shrink into it rather than overflow
        return juce::jlimit (lo, juce::jmax (lo, available), wanted);
    }

    /** Places the chips in 'area' when 'apply' is set; returns the number of rows they take (at least one). */
    template <typename Chips>
    int layout (const Chips& chips, juce::Rectangle<int> area, int padding, bool apply)
    {
        int x = area.getX(), y = area.getY(), rows = 1;

        for (const auto& chip : chips)
        {
            const int w = width (chip->getButtonText(), padding, area.getWidth());

            if (x + w > area.getRight() && x > area.getX())
            {
                x = area.getX();
                y += rowStep;
                ++rows;
            }

            if (apply)
                chip->setBounds (x, y, w, height);

            x += w + gap;
        }

        return rows;
    }
}

/** A button that captures a key press for a hotkey: click, press the key (Esc cancels). */
class HotkeyButton : public juce::TextButton
{
public:
    HotkeyButton() { setWantsKeyboardFocus (false); }

    std::function<void (const juce::String& description)> onHotkeyChanged;
    /** The refusal text, or empty when a new capture starts or a hotkey is set/cleared. */
    std::function<void (const juce::String& reason)> onRejectionChanged;
    /** A reason to refuse the key, or an empty string. */
    std::function<juce::String (const juce::KeyPress&)> validate;
    /** The capture began (true) / ended (false): the owner suspends the live hotkeys meanwhile, or the key being
        chosen would fire the group it is already bound to. */
    std::function<void (bool capturing)> onCaptureChanged;
    /** Whether a virtual key is held, for telling a number pad digit from the top row's (GlobalHotkeys::withNumberPad).
        Empty reads the real keyboard state; tests hand the keys in - a hidden desktop's thread cannot set the keyboard
        state of anything but the modifier keys. */
    std::function<bool (int virtualKey)> keyIsDown;

    bool isCapturing() const noexcept { return capturing; }

    void setHotkey (const juce::String& description)
    {
        hotkey = description;

        if (onRejectionChanged)
            onRejectionChanged ({});

        if (! capturing)
            setButtonText (hotkey.isEmpty() ? tr ("없음 (눌러서 지정)") : hotkey);
    }

    const juce::String& getHotkey() const noexcept { return hotkey; }

    void clicked() override
    {
        if (capturing)
            return;

        if (onRejectionChanged)
            onRejectionChanged ({});

        capturing = true;
        setWantsKeyboardFocus (true);
        grabKeyboardFocus();
        setButtonText (tr ("키를 누르세요... (Esc 취소)"));

        if (onCaptureChanged)
            onCaptureChanged (true);
    }

    bool keyPressed (const juce::KeyPress& pressed) override
    {
        if (! capturing)
            return false;

        if (pressed.getModifiers().isAnyModifierKeyDown() && pressed.getKeyCode() == 0)
            return true;   // a lone modifier: keep waiting for the key

        const auto key = GlobalHotkeys::withNumberPad (pressed, keyIsDown);   // Ctrl / Alt + numpad 9 reaches us as the top row's 9
        finishCapture();

        if (key.isKeyCode (juce::KeyPress::escapeKey))
            return true;

        if (validate)
        {
            if (const auto reason = validate (key); reason.isNotEmpty())
            {
                if (onRejectionChanged)
                    onRejectionChanged (reason);
                return true;
            }
        }

        if (onHotkeyChanged)
            onHotkeyChanged (key.getTextDescription());

        return true;
    }

    void focusLost (FocusChangeType) override
    {
        if (capturing)
            finishCapture();
    }

private:
    void finishCapture()
    {
        capturing = false;
        setWantsKeyboardFocus (false);
        setHotkey (hotkey);

        if (onCaptureChanged)
            onCaptureChanged (false);
    }

    juce::String hotkey;
    bool capturing = false;
};

/** A picker whose owner refills it only while the operator is not in the middle of a pick from it - busy(): its list is
    open, or an item is selected whose change the owner has not handled yet. JUCE hands back the number of the item
    picked in the list as it opened, and sends the change after the list has closed: a refill in between gives the pick
    to another item, or loses it. The owner brings it up to date as its list is about to open (beforeListOpens), and
    calls settle() in onChange and after selecting from code. It also says when the list picks the item already
    selected, which JUCE sends no change for (onRepick): the operator asking for the same device again - how the status
    line's "check the device in the settings" is followed once it is plugged back in. */
class RepickComboBox : public juce::ComboBox
{
public:
    std::function<void()> onRepick;
    std::function<void()> beforeListOpens;

    /** An item whose pick, when it is the item already selected, is told to onRepick. */
    void addRepickableItem (const juce::String& text, int id)
    {
        jassert (text.isNotEmpty() && id != 0);
        getRootMenu()->addItem (juce::PopupMenu::Item (text).setID (id).setAction (
            [safe = juce::Component::SafePointer<RepickComboBox> (this), id]
            {
                // JUCE runs this after it has selected the pick (another item: its onChange follows, not handled yet), so
                // the pick is compared with the selection the owner handled last - also one an arrow key made in the
                // open list - and only that item picked again is a repick
                if (safe != nullptr && id == safe->settledId && safe->onRepick)
                    safe->onRepick();
            }));
    }

    void showPopup() override
    {
        {
            // A click or Enter has JUCE mark the list open first and show it a message later: until the copy below is
            // made, this box may still be brought up to date
            const juce::ScopedValueSetter<bool> preparing (opening, true);
            if (beforeListOpens)
                beforeListOpens();
        }
        if (! isShowing())   // brought up to date into a layout without it: no list
        {
            hidePopup();
            return;
        }
        juce::ComboBox::showPopup();
    }

    /** The operator is in the middle of a pick: the list is open, or an item is selected whose change is unhandled. */
    bool busy() const noexcept { return (isPopupActive() && ! opening) || getSelectedId() != settledId; }
    /** What is selected now has been handled (or was selected from code). */
    void settle() noexcept { settledId = getSelectedId(); }

private:
    int settledId = 0;
    bool opening = false;
};

/** A device input / output picker filled from the device's channel names. */
inline void fillChannelCombo (juce::ComboBox& combo, const juce::StringArray& names, bool pairs, int fallbackCount)
{
    combo.clear (juce::dontSendNotification);
    const int count = names.isEmpty() ? fallbackCount : names.size();

    const int width = pairs ? 2 : 1;
    for (int i = 0; i + width <= count; i += width)
        combo.addItem (deviceChannelLabel (i, pairs, names), i + 1);
}

/** Select a saved input or master pair without changing its route. Direct-output lists use their own policy. */
inline void selectSavedChannel (juce::ComboBox& combo, const juce::StringArray& names, int first, bool pairs)
{
    const bool available = first >= 0 && first + (pairs ? 1 : 0) < names.size();
    const auto text = deviceChannelLabel (first, pairs, names);

    if (combo.indexOfItemId (first + 1) < 0 && available)
        combo.addItem (text, first + 1);

    combo.setSelectedId (first + 1, juce::dontSendNotification);
    if (combo.getSelectedId() == 0)
        combo.setText (text, juce::dontSendNotification);
    combo.setColour (juce::ComboBox::textColourId, available ? Palette::text : Palette::meterYellow);
}

/** Display the effective pair (one output for a mono bus: pairs = false) without changing the session's requested
    ASIO routing. Off ASIO a mono bus still goes to 1-2. */
inline void fillDirectOutputCombo (juce::ComboBox& combo, juce::Button& toggle, const juce::StringArray& names,
                                   bool asio, bool hasOutput, int requested, bool enabled, bool pairs = true)
{
    combo.setTooltip ({});
    if (asio)
    {
        fillChannelCombo (combo, names, pairs, MixSession::maxDeviceChannels);
        combo.setSelectedId (requested + 1, juce::dontSendNotification);
        if (combo.getSelectedId() == 0) combo.setText (tr ("없음"), juce::dontSendNotification);
    }
    else
    {
        combo.clear (juce::dontSendNotification);
        combo.addItem (hasOutput ? juce::String ("1-2") : tr ("없음"), 1);
        combo.setSelectedId (1, juce::dontSendNotification);
        if (requested != 0)
            combo.setTooltip (pairs ? trf ("ASIO에서는 {0}-{1}로 나갑니다", juce::String (requested + 1), juce::String (requested + 2))
                                    : trf ("ASIO에서는 {0}번으로 나갑니다", juce::String (requested + 1)));
    }
    toggle.setEnabled (asio || hasOutput);
    combo.setEnabled ((asio || hasOutput) && enabled);
}

} // namespace gocue::livemix
