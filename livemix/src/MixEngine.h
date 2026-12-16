#pragma once

#include "audio/LoudnessMeter.h"
#include "MixModel.h"
#include "HostTransport.h"
#include "ObsSender.h"
#include "CollabAudio.h"
#include "recording/Recorder.h"
#include "studio/StudioEngine.h"
#include "audio/PluginChain.h"
#include "audio/PluginHost.h"

#include <juce_audio_devices/juce_audio_devices.h>

#include <array>
#include <cmath>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace gocue::livemix
{

class MonitorOutput;
namespace studio { class StudioController; }

/** The live graph driven by one capture device, with an optional independent monitor:

        mic: device input(s) -> [FX pre tap] -> chain -> meter / [FX post tap] -> mic ON/OFF ramp -> [aux sends] -> pan -> master bus / direct output pair
        aux: sum of stereo mic sends -> [mono fold] -> aux chain -> [mono fold] -> meter -> ON/OFF ramp
             -> mono direct output (before pan); pan/balance -> master bus / stereo direct output pair
        FX channel: sum of sends -> FX chain -> return amount -> master bus / direct output pair
        master bus -> master chain -> main output pair

    Parameters are atomics (no lock for a live change); the graph's node lists change under a short lock (a pointer
    swap); plugins are created and destroyed on the message thread outside it. renderBlock() is the whole callback
    and runs offline in the tests. */
class MixEngine : private juce::AudioIODeviceCallback, private juce::Timer
{
public:
    static constexpr int maxChannels = MixSession::maxChannels;
    static constexpr int maxAux = MixSession::maxAux;
    static constexpr int maxFx = MixSession::maxFx;
    static constexpr int maxDeviceChannels = MixSession::maxDeviceChannels;
    static constexpr double onOffRampSeconds = 0.005;
    static constexpr double panRampSeconds = 0.010;

    explicit MixEngine (const juce::String& obsMappingName = {});
    ~MixEngine() override;
    recording::Recorder& getRecorder() noexcept { return recorder; }
    studio::StudioEngine& getStudio() noexcept { return studioEngine; }
    // Message thread. Freezes the current room/seat identities at the start of a take.
    bool startRecording (const recording::Options&);
    void setRecordingContext (bool collabOpen, const std::array<recording::TrackIdentity, 3>&);
    const std::array<juce::String, 2>& getPeerRingNames() const noexcept { return peerRingNames; }

    /** Saved device, then first ASIO device, then the Windows default capture/render endpoints. */
    juce::String initialise (const MixDevice* saved);
    /** Opens the requested backend/endpoints. A failed change restores both devices and their channel masks.
        All device lifecycle methods run on the message thread. Non-positive rate/buffer use driver defaults. */
    juce::String openDevice (const MixDevice& wanted);
    MixDevice getOpenDevice() const;
    /** Message thread: how many times openDevice() ran - a device change the app asked for, unlike a driver reset. */
    int getOpenCount() const noexcept { return openCount; }
    struct DeviceFormat
    {
        enum class Kind { none, asio, windowsShared, windowsExclusive };
        Kind kind = Kind::none;
        int inputBits = 0;   bool inputFloat = false;
        int outputBits = 0;  bool outputFloat = false;
        double inputDeviceRate = 0, outputDeviceRate = 0;
        double inputStreamRate = 0, outputStreamRate = 0;
        int inputAccepted = 0, outputAccepted = 0;
        bool inputRefused = false, outputRefused = false;
    };
    /** Message thread: the open directions' hardware format, including the independent monitor. */
    DeviceFormat getDeviceFormat() const;
   #if JUCE_WINDOWS && JUCE_WASAPI
    /** Pure mapping; the output info may come from the split monitor instead of the capture device. */
    static DeviceFormat describeDeviceFormat (DeviceFormat::Kind kind, const juce::WasapiFormatInfo& input,
                                              const juce::WasapiFormatInfo& output, const juce::String& choice, int asioBits = 0);
   #endif
    bool isSplitMonitor() const noexcept { return splitMonitor.load (std::memory_order_acquire); }
    bool isMonitorRunning() const noexcept;
    /** The open device plays as it was opened: its input, and the separate monitor output when it has one. Only then is
        it reused as it is (the same device picked again, a session saved with it); a stopped part is reopened. */
    bool isRunningWhole() const noexcept { return isDeviceRunning() && (! isSplitMonitor() || isMonitorRunning()); }
    /** A new buffer size on the running device (every channel kept). */
    juce::String setBufferSize (int samples);
    /** Closes and reopens the current device (the driver's control panel asked for a restart). "" on success. */
    juce::String restartDevice();
    /** After a device change: every input and output of the device is enabled. A refused widening goes back to the
        channels that worked (JUCE closes the device on a failed reconfiguration). */
    juce::String openAllChannels();
    /** Opens the device a session was saved with (name, rate, buffer, every channel) when it is not the one running.
        "" when it runs (or the session names none); otherwise why not - the device that was running is kept then. */
    juce::String openSessionDevice (const MixDevice& device);
    void shutdown();
    juce::AudioDeviceManager& getDeviceManager() noexcept { return deviceManager; }
    PluginHost& getPluginHost() noexcept { return pluginHost; }
    ObsSender& getObsSender() noexcept { return obsSender; }
    collab::CollabAudio& getCollab() noexcept { return collab; }
    void setObsEnabled (bool enabled);
    bool isDeviceRunning() const noexcept { return deviceRunning.load (std::memory_order_acquire); }
    double getSampleRate() const noexcept { return sampleRate.load (std::memory_order_relaxed); }
    int getBlockSize() const noexcept { return blockSize.load (std::memory_order_relaxed); }
    int getNumDeviceInputs() const noexcept { return numDeviceInputs.load (std::memory_order_relaxed); }
    int getNumDeviceOutputs() const noexcept { return numDeviceOutputs.load (std::memory_order_relaxed); }
    /** Input + output latency of the device, in milliseconds (0 offline). */
    double getLatencyMs() const;
    /** Share of the block time the last callbacks needed (0..1+, smoothed). */
    double getDspLoad() const noexcept { return dspLoad.load (std::memory_order_relaxed); }
    /** A mic that is OFF (its ramp finished) skips its plugin chain: no CPU for it, like a DAW's archived track. The
        plugins keep their state from before the switch, so a delay or reverb inside a mic chain can let a little of
        the old sound out when the mic comes back on - the reason this can be turned off. */
    void setSkipChainWhenOff (bool skip) noexcept { skipChainWhenOff.store (skip, std::memory_order_relaxed); }
    bool getSkipChainWhenOff() const noexcept { return skipChainWhenOff.load (std::memory_order_relaxed); }
    void setSendTransport (bool enabled) noexcept { transport.setSendTransport (enabled); }
    bool getSendTransport() const noexcept { return transport.getSendTransport(); }
    int getXRunCount() const;

    /** Offline preparation (the callback supplies the physical input mask when the device starts). */
    void prepare (double newSampleRate, int newBlockSize, const juce::BigInteger& activeInputs = {});
    /** Renders one block: the outputs are cleared and then written. Inputs / outputs may have fewer channels than
        the graph refers to (those refer to silence / go nowhere). */
    void renderBlock (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numSamples);

    /** Makes the graph match the session. Without 'restoreChains' (a structural edit) existing nodes are reused by id
        with their live chains untouched and only added nodes are built. With it (a file opened) every node and the
        master chain are rebuilt with their saved plugins, off the graph, and published in one swap: the callback
        never runs a mix of old and new. Plugin errors go to 'errors'. */
    void applySession (const MixSession& session, juce::StringArray* errors = nullptr, bool restoreChains = false);
    /** Copies the live plugin states / order into the session's chain fields (before a save). */
    /** False when a plugin could not report its state: the session is not a faithful copy, do not save it as one. */
    bool captureLivePluginStates (MixSession& session) const;

    void setChannelOn (const juce::Uuid& id, bool on);
    /** The mic mute group: a muted channel is silent (the same ramp as OFF) whatever its own switch says. */
    void setChannelMuted (const juce::Uuid& id, bool muted);
    /** Every mic / every FX at once (the top bar's 마이크 뮤트 / FX 뮤트): on top of the channels' own mutes, and seen
        by a channel built later too - one added while all are muted starts silent instead of until the next apply. */
    void setAllChannelsMuted (bool muted) noexcept;
    void setAllFxMuted (bool muted) noexcept { allFxMuted.store (muted, std::memory_order_relaxed); }
    bool areAllChannelsMuted() const noexcept { return allChannelsMuted.load (std::memory_order_relaxed); }
    bool areAllFxMuted() const noexcept { return allFxMuted.load (std::memory_order_relaxed); }
    /** Only the master's contribution to the device output; OBS, collab and recording keep the master bus. */
    void setMonitorMuted (bool muted) noexcept { monitorMuted.store (muted, std::memory_order_relaxed); }
    bool isMonitorMuted() const noexcept { return monitorMuted.load (std::memory_order_relaxed); }
    void setChannelInput (const juce::Uuid& id, int first, bool stereo);
    void setChannelAuxSend (const juce::Uuid& channelId, const juce::Uuid& auxId, bool send);
    void setAuxOn (const juce::Uuid& id, bool on);
    void setAuxMono (const juce::Uuid& id, bool mono);
    void setAuxOutput (const juce::Uuid& id, const MixOutput& output);
    void setAuxPan (const juce::Uuid& id, double pan);
    void setChannelOutput (const juce::Uuid& id, const MixOutput& output);
    void setChannelPan (const juce::Uuid& id, double pan);
    void setSend (const juce::Uuid& channelId, const juce::Uuid& fxId, double amount, bool pre);
    void setFxReturn (const juce::Uuid& fxId, double amount);
    void setFxMono (const juce::Uuid& fxId, bool mono);
    /** The FX's own ON/OFF: OFF ramps its return to silence like the mute group, the amount kept. */
    void setFxOn (const juce::Uuid& fxId, bool on);
    /** The FX mute group: a muted FX's return ramps to silence, its return amount kept. */
    void setFxMuted (const juce::Uuid& fxId, bool muted);
    void setFxOutput (const juce::Uuid& fxId, const MixOutput& output);
    void setMasterOutput (int first);
    /** 녹음 모니터 (gom 2026-12-10): where the 레코딩 window's regions play - another output pair of this same device
        (its left channel, 0-based), or -1 for the master's pair (기본). The collab send keeps the playback either way;
        a pair the device does not have plays on the master's pair. */
    void setPlaybackOutput (int first) noexcept
    {
        playbackFirst.store (first < 0 ? -1 : juce::jmin (first, maxDeviceChannels - 2), std::memory_order_relaxed);
    }
    int getPlaybackOutput() const noexcept { return playbackFirst.load (std::memory_order_relaxed); }

    PluginChain* getChannelChain (const juce::Uuid& id) const noexcept;
    PluginChain* getAuxChain (const juce::Uuid& id) const noexcept;
    PluginChain* getFxChain (const juce::Uuid& id) const noexcept;
    PluginChain& getMasterChain() noexcept { return *master.chain; }
    /** The LUFS meter of the master output (fed after the master chain, before the output pair). */
    LoudnessMeter& getLoudnessMeter() noexcept { return loudness; }
    void forEachChain (const std::function<void (PluginChain&)>& fn) const;

    struct Meter { float left = 0.0f, right = 0.0f; };
    /** Peak since the last read (the UI holds and decays). */
    Meter readChannelMeter (const juce::Uuid& id);
    Meter readAuxMeter (const juce::Uuid& id);
    Meter readFxMeter (const juce::Uuid& id);
    Meter readMasterMeter();
    Meter readCollabMeter (unsigned slotIndex) noexcept { return slotIndex < 2 ? collabMeters[slotIndex].take() : Meter {}; }

private:
    friend class studio::StudioController;
    friend struct MixEngineTestAccess;
    friend struct MixTransportTestAccess;
    friend struct CollabEngineTestAccess;
    friend struct RecordingEngineTestAccess;
    struct MeterCell
    {
        std::atomic<float> left { 0.0f }, right { 0.0f };

        void push (float l, float r) noexcept
        {
            if (! std::isfinite (l)) l = 0.0f;   // a NaN would sit in the hold for ever
            if (! std::isfinite (r)) r = 0.0f;
            float cur = left.load (std::memory_order_relaxed);
            while (l > cur && ! left.compare_exchange_weak (cur, l, std::memory_order_relaxed)) {}
            cur = right.load (std::memory_order_relaxed);
            while (r > cur && ! right.compare_exchange_weak (cur, r, std::memory_order_relaxed)) {}
        }

        Meter take() noexcept { return { left.exchange (0.0f, std::memory_order_relaxed), right.exchange (0.0f, std::memory_order_relaxed) }; }
    };

    struct Send
    {
        std::atomic<float> amount { 0.0f };
        std::atomic<bool> pre { false };
        float current = 0.0f;   // audio thread: the level the last block ended on (a change ramps across the block)
    };

    struct AuxSend
    {
        std::atomic<bool> enabled { false };
        float current = 0.0f;   // audio thread: the same duration as the mic ON/OFF ramp
    };

    // Audio thread: a level in samples of the ON/OFF ramp for each possible starting output.
    // Moving a pair fades the old and new destinations independently, without scaling the source bus.
    struct OutputPairs
    {
        std::array<int, maxDeviceChannels> levels {};
        bool initial = true;
    };

    struct OutputRoutes
    {
        std::atomic<bool> toMaster { true }, direct { false };
        std::atomic<int> directFirst { 2 };
        int masterLevel = -1;
        OutputPairs pairs;
        void set (const MixOutput&, bool mono = false);
        void reset() noexcept { masterLevel = -1; pairs.initial = true; }
    };

    struct AuxNode
    {
        juce::Uuid id;
        std::atomic<bool> on { true };
        std::atomic<bool> mono { false };
        std::atomic<float> pan { 0.0f };
        OutputRoutes output;
        std::unique_ptr<PluginChain> chain = std::make_unique<PluginChain>();
        juce::AudioBuffer<float> bus;   // sized outside the callback; one prepared chunk, always two channels
        float onGain = 1.0f;   // audio thread
        bool processedWhileOff = false;   // graph lock: reset the metered chain before opening its switch
        bool monoApplied = false;   // audio thread: fold, pan law and direct routing change together at silence
        float switchGain = 1.0f;
        int directFirstApplied = 2;   // keep the old mono output until its pair alignment can change silently
        std::array<float, 2> panCurrent { 1.0f, 1.0f }, panTarget { 1.0f, 1.0f };
        int panRemaining = 0;
        MeterCell meter;
    };

    struct ChannelNode
    {
        juce::Uuid id;
        std::atomic<bool> on { true };
        std::atomic<bool> muted { false };   // by the mic mute group: silent like OFF, the switch untouched
        std::atomic<int> inputFirst { 0 };
        std::atomic<bool> stereo { false };
        std::atomic<float> pan { 0.0f };
        OutputRoutes output;
        std::unique_ptr<PluginChain> chain = std::make_unique<PluginChain>();
        std::array<Send, (size_t) maxFx> sends;
        std::array<AuxSend, (size_t) maxAux> auxSends;
        MeterCell rawInputMeter;
        float onGain = 1.0f;   // audio thread
        bool processedWhileOff = false;
        std::array<float, 2> panCurrent { 1.0f, 1.0f }, panTarget { 1.0f, 1.0f };   // audio thread: gain ramps continue across blocks
        int panRemaining = 0;   // samples left in the 10 ms ramp
        MeterCell meter;
    };

    struct FxNode
    {
        juce::Uuid id;
        std::atomic<float> returnAmount { 1.0f };
        std::atomic<bool> on { true };       // its own switch: OFF is silent like the group's mute
        std::atomic<bool> muted { false };   // by the FX mute group: the return ramps to silence, the amount kept
        float returnCurrent = 1.0f;   // audio thread: the level the last block ended on
        std::atomic<bool> mono { false };
        OutputRoutes output;
        std::unique_ptr<PluginChain> chain = std::make_unique<PluginChain>();
        MeterCell meter;
    };

    struct MasterNode
    {
        std::unique_ptr<PluginChain> chain = std::make_unique<PluginChain>();
        std::atomic<int> outputFirst { 0 };
        MeterCell meter;
    };

    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels,
                                           float* const* outputChannelData, int numOutputChannels,
                                           int numSamples, const juce::AudioIODeviceCallbackContext& context) override;
    void audioDeviceAboutToStart (juce::AudioIODevice* device) override;
    void audioDeviceStopped() override;
    void audioDeviceError (const juce::String& errorMessage) override;

    juce::AudioIODeviceType* findType (const juce::String& name);
    void ensureCallback();
    void removeCallback();
    struct MonitorAccess;
    void timerCallback() override; // device lifecycle work, never posted from either audio callback
    int outputFirst (int requested, bool mono = false) const noexcept;
    ChannelNode* findChannel (const juce::Uuid& id) const noexcept;
    AuxNode* findAux (const juce::Uuid& id) const noexcept;
    FxNode* findFx (const juce::Uuid& id) const noexcept;
    void resumeMutedChains() noexcept;
    static void addToOutputs (float* const* outputs, int numOutputs, int first, const juce::AudioBuffer<float>& source, int offset, int numSamples) noexcept;
    void finishOutput (float* const* outputs, int numOutputs, int offset, const collab::contracts::RenderedSources&,
                       float* const* splitBuffer, MonitorOutput*, collab::contracts::AudioSourceView masterSource) noexcept;
    juce::AudioDeviceManager deviceManager;
    PluginHost pluginHost;
    ObsSender obsSender;
    const std::array<juce::String, 2> peerRingNames;
    collab::CollabAudio collab;
    recording::Recorder recorder;
    recording::StartRequest recordingContext; // message thread only
    uint32_t recordingFormatEpoch = 1;
    std::array<MeterCell, 2> collabMeters;
    // Busy-graph output must not touch buffers being resized by prepare().
    std::array<std::array<float, 512>, 2> collabMonitorSilence {};
    bool callbackAdded = false;
    // Ownership stays on the message thread. Unpublish, then observe no readers before stop/destruction.
    // The graph and input lifecycle callbacks only use MonitorAccess; neither waits for a rebuild.
    std::unique_ptr<MonitorOutput> monitor;
    std::atomic<MonitorOutput*> publishedMonitor { nullptr };
    std::atomic<unsigned> monitorReaders { 0 };
    std::atomic<bool> monitorRestartRequested { false }; // an input restart while the monitor is unpublished
    MixDevice openedDevice;
    int openCount = 0;   // openDevice() calls (message thread)
    // The device last opened on purpose, brought back when it stops on its own and leaves no device open: an
    // interface that drops off USB for a second comes back by itself, but JUCE's ASIO reset reopens it once, before it
    // is back, and then gives up (the bar's "no audio device" until the operator picks it again). Message thread.
    MixDevice recoverDevice;
    double recoverDueMs = 0.0;   // Time::getMillisecondCounterHiRes() of the next try; 0 = not scheduled yet
    int recoverTries = 0;
    void recoverStoppedDevice();
    std::atomic<bool> splitMonitor { false }, stereoOutputsOnly { false };

    juce::CriticalSection lock;   // the node lists and the buffers: held by the callback, taken briefly by edits
    studio::StudioEngine studioEngine;
    HostTransport transport;     // outlives every chain's optional timing hook
    std::vector<std::unique_ptr<ChannelNode>> channels;
    std::vector<std::unique_ptr<AuxNode>> auxNodes;
    std::vector<std::unique_ptr<FxNode>> fxNodes;
    MasterNode master;
    LoudnessMeter loudness;   // the master output, K-weighted: what the LUFS window shows

    juce::AudioBuffer<float> chBuf, preBuf, masterBus, monitorStage;
    juce::AudioBuffer<float> studioPlayback, studioSend, partnerRawSend;
    std::array<juce::AudioBuffer<float>, (size_t) maxFx> fxBus;

    std::atomic<double> sampleRate { 48000.0 };
    std::atomic<int> blockSize { 256 };
    std::atomic<bool> deviceRunning { false };
    std::atomic<bool> skipChainWhenOff { true };
    std::atomic<bool> allChannelsMuted { false }, allFxMuted { false };   // the top bar's 마이크 뮤트 / FX 뮤트
    std::atomic<bool> monitorMuted { false };
    std::atomic<int> playbackFirst { -1 };   // 녹음 모니터: -1 = the master's pair
    OutputPairs monitorPairs;   // audio thread: only the master's contribution to the output
    std::atomic<int> numDeviceInputs { 0 }, numDeviceOutputs { 0 };
    std::atomic<double> dspLoad { 0.0 };
    std::atomic<double> inputLatencyMs { 0.0 }, outputLatencyMs { 0.0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MixEngine)
};

} // namespace gocue::livemix
