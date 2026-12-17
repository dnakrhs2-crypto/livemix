#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <iterator>

namespace gocue::livemix::studio
{

/** Keep on the window's message thread. JUCE reports both Enter keys as returnKey. */
class StudioReturnKeyHook
{
public:
    StudioReturnKeyHook();
    ~StudioReturnKeyHook();
    bool lastReturnWasNumberPad() const noexcept;

private:
    void* hook = nullptr;
    JUCE_DECLARE_NON_COPYABLE (StudioReturnKeyHook)
};

/** The keys the 레코딩 window keeps for itself (StudioWindow's keyPressed: Space, Enter, the edits, the session, the view).
    The settings refuse them for 레코딩 녹음 시작, the window's own record key: it is checked before them.
    Enter (to the start, 0.32.0) came after the record key: one stored as Enter reads back as R (LiveMixSettings). */
inline bool windowUsesKey (const juce::KeyPress& key)
{
    using Key = juce::KeyPress;
    constexpr int ctrl = juce::ModifierKeys::commandModifier, shift = juce::ModifierKeys::shiftModifier,
                  alt = juce::ModifierKeys::altModifier;
    const Key keys[] = { Key (Key::spaceKey), Key (Key::returnKey), Key (Key::deleteKey), Key (Key::backspaceKey),
                         Key ('g', 0, 0), Key ('h', 0, 0), Key ('[', ctrl | alt, 0), Key (']', ctrl | alt, 0),
                         Key ('n', ctrl, 0), Key ('s', ctrl, 0), Key ('s', ctrl | shift, 0), Key ('c', ctrl, 0),
                         Key ('e', ctrl, 0), Key ('x', ctrl, 0), Key ('v', ctrl, 0), Key ('z', ctrl, 0),
                         Key ('z', ctrl | shift, 0), Key ('y', ctrl, 0) };
    return std::any_of (std::begin (keys), std::end (keys), [&key] (const Key& k) { return k == key; });
}

} // namespace gocue::livemix::studio
