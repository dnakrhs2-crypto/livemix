#pragma once

#include "StudioModel.h"
#include "StudioPeaks.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_events/juce_events.h>

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace gocue::livemix { class MixEngine; }
namespace gocue::livemix::studio
{

/** Plays and records the 레코딩 window's session inside MixEngine's callback.

    Sound paths (gom 2026-12-09):
        recording : each armed track's device input(s), raw mic input (before the plugin chain, ON/OFF and pan),
                    or dedicated partner raw block -> one WAV per track and take (24-bit, the device rate)
        playback  : the session's tracks (mute / solo, fades) -> 녹음 모니터: the main pair (기본) or another output pair
                    of the same device, heard even with monitoring off - and the collab send (the remote director hears
                    the takes) - never OBS, never
                    간단 레코딩 (the master recording) and never the LUFS meter
        collab    : while the window is open the partner receives, as chosen, the master bus (플러그인 소리, as before)
                    or the mics' raw inputs (원음: each mic's input after its ON/OFF switch, mono mics centred, no
                    plugin, no pan); plus the playback. With the window closed: the master bus, exactly as before.

    MixEngine owns one (MixEngine::getStudio()). The message-thread side is below; the audio-thread hooks MixEngine
    calls are the implementation's to choose (no allocation, no lock, no file access on the callback). */
class StudioEngine
{
public:
    StudioEngine();
    ~StudioEngine();

    PeakStore& getPeaks() noexcept;

    //==============================================================================
    // Message thread

    /** The session to play (call after every edit; publishes an immutable copy to the callback). */
    void setSession (const Session&);

    /** Starts playing from 'from'. False when the device is not running. */
    bool play (Frames from);

    RecordingBlock recordingBlock() const;
    PartnerTakeQuality getTakeQuality (const juce::Uuid& trackId) const;

    /** Starts a take at 'from' on the armed tracks with an available input, playing the others, writing
        '<audioFolder>/<track name>_NN.wav' (the next free NN). "" when it started, otherwise why not, ready to show:
        no armed track, the device stopped, the device rate differs from the session's, the folder cannot be written. */
    juce::String record (Frames from, const juce::File& audioFolder, std::set<juce::File> historyFiles = {},
                         RecordingBlock* blocked = nullptr);

    /** Stops playing / recording. A take that ran comes back as one clip per recorded track (track id, clip), for
        Edit::placeTake; empty otherwise. */
    std::vector<std::pair<juce::Uuid, Clip>> stop();

    bool isPlaying() const noexcept;     // true while recording too
    bool isRecording() const noexcept;
    /** Where the transport is now (frames on the timeline); the start position when stopped. */
    Frames getPosition() const noexcept;

    /** While recording: per recorded track the take so far (position, length, file, channels), to draw it growing. */
    std::vector<std::pair<juce::Uuid, Clip>> takesInProgress() const;

    /** A take stopped by itself (the device stopped, the disk filled, a write failed): what was written is kept and
        comes back from the next stop(). Message thread; 'reason' is ready to show. */
    std::function<void (const juce::String& reason)> onTakeInterrupted;

    enum class CollabSource { plugin, raw };
    /** The partner's feed while the window is open; nullopt = the window is closed (the master bus, as before). */
    void setCollabSource (std::optional<CollabSource> whileWindowOpen);

private:
    friend class gocue::livemix::MixEngine;
    friend class StudioController;
    friend struct StudioEngineTestAccess;
    bool finishPartnerTake();
    void setPartnerInputs (PartnerDirectory*, const PartnerInputs&);
    void clearTakeQuality();
    float readPartnerLevel (const juce::Uuid& trackId, int side) noexcept;
    void useGraphLock (juce::CriticalSection&);
    void prepare (double rate, int block, const juce::BigInteger& activeInputs);
    void deviceStopped();
    void stopIfRecordingChannel (const juce::Uuid&);
    void beginChunk (const float* const* inputs, int numInputs, int offset, int frames) noexcept;
    void captureRaw (const juce::Uuid& channelId, const juce::AudioBuffer<float>&) noexcept;
    bool renderPlaybackChunk (juce::AudioBuffer<float>& playback, int frames) noexcept;
    void capturePartnerRaw (const PartnerRawBlocks&) noexcept;
    void commitChunk (int frames) noexcept;
    bool finishChunk (juce::AudioBuffer<float>& playback, int frames) noexcept;
    std::optional<CollabSource> collabSource() const noexcept;
    double takeRate() const noexcept;
    double deviceRate() const;
    juce::uint64 activeDeviceInputs() const noexcept;
    float readDeviceInputLevel (int first) noexcept;
    juce::ChangeBroadcaster deviceChanges;
    struct Impl;
    std::unique_ptr<Impl> impl;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioEngine)
};

} // namespace gocue::livemix::studio
