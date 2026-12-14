#pragma once

#include "LiveMixSettings.h"
#include "ControlServer.h"
#include "MixEngine.h"
#include "TrackHotkeys.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <utility>

namespace gocue::livemix
{

/** 설정: the language, audio backend, input/monitor, rate/buffer (ASIO also has its driver's panel), tray behaviour,
    the global hotkeys, external control, the online backup note. Non-modal, single instance. */
namespace SettingsDialog
{
    using AcceptedFormatsQuery = std::function<std::pair<int, int>()>; // optional capability seam for non-WASAPI devices
    /** The open session's mics and FX for their ON/OFF hotkey rows (asked again by tracksChanged()). */
    using TrackList = std::function<std::vector<TrackHotkeys::Track>()>;
    /** 'onDeviceChanged': a device opened from here (a pick, a rate, a buffer) - the app takes it as the one chosen.
        'onOpenFailed': an open from here failed and the device that ran is back (or none runs) - the app shows what
        runs, and the session keeps asking for its own device.
        'onRestart': another language was picked and its restart agreed to - the app quits its usual way and starts
        again.
        'onMonitorButtonChanged': the '모니터링 끄기' tick changed (saved already; unticked also saved the monitor back
        on) - the app shows or hides the top bar's switch and applies the monitor state.
        'onChannelAddLockChanged': the '채널 추가 버튼 잠금' tick changed (saved already) - the app locks or frees its two
        add-channel buttons. */
    void show (MixEngine& engine, LiveMixSettings& settings, juce::Component* centreAround, std::function<void()> onDeviceChanged,
               std::function<void()> onHotkeysChanged, std::function<void (bool capturing)> onHotkeyCapture,
               std::function<ControlServer::Status()> controlStatus, std::function<void (bool)> controlEnabled,
               AcceptedFormatsQuery acceptedFormats = {}, std::function<void()> onOpenFailed = {}, TrackList tracks = {},
               std::function<void()> onRestart = {}, std::function<void()> onMonitorButtonChanged = {},
               std::function<void()> onTrayChanged = {}, std::function<void()> onChannelAddLockChanged = {});
    void closeIfOpen();
    /** The session's mics / FX changed (added, removed, renamed, another session): an open settings window redraws
        its ON/OFF hotkey rows. */
    void tracksChanged();

    /** Where the window opens and how far its inside resizes, for the screen it opens on. */
    struct Placement
    {
        juce::Rectangle<int> bounds;                    // without the native frame: no taller than the content and 640 px (70% of
                                                        // a smaller screen) - the wheel scrolls the rest - centred with its frame
        int minWidth, maxWidth, minHeight, maxHeight;   // the inside's resize limits (ClientLimits adds the frame)
    };
    Placement placement (int width, int contentHeight, juce::Point<int> centre, juce::Rectangle<int> screen, juce::BorderSize<int> frame);

    /** Resize limits for a window's inside. JUCE holds the whole window, frame included, to a constrainer's limits, so each
        check adds the frame the window has then: limits made once with the opening frame squeezed the settings under their
        width on a monitor whose scale rounds the borders wider. */
    class ClientLimits : public juce::ComponentBoundsConstrainer
    {
    public:
        ClientLimits();
        void setClientLimits (int minWidth, int maxWidth, int minHeight, int maxHeight);
        void checkBounds (juce::Rectangle<int>& bounds, const juce::Rectangle<int>& previous, const juce::Rectangle<int>& limits,
                          bool stretchingTop, bool stretchingLeft, bool stretchingBottom, bool stretchingRight) override;

        std::function<juce::BorderSize<int>()> frameNow;   // the window's native frame at this moment

    private:
        int minW = 0, maxW = 0, minH = 0, maxH = 0;
    };

    /** The Windows "start with Windows" Run entry for this exe. */
    void setStartWithWindows (bool on);
}

} // namespace gocue::livemix
