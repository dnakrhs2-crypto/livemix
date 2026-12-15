#pragma once

#include "model/Cue.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace gocue
{

/** An ordered list of plugin inserts, processed in place on a stereo buffer.

    Editing happens on the message thread; process() runs on the audio thread and only
    takes a short lock around the slot list, so instances are created / prepared before
    they are inserted and destroyed after they have been removed. Each plugin is called
    under its own callback lock and skipped while it is suspended, as JUCE's own hosts do. */
class PluginChain : private juce::AudioProcessorListener
{
public:
    /** Optional graph clock, owned by the host and outliving the chain. Null keeps Enqueue's playhead untouched.
        Audio thread only: no locks or allocation in these methods. The block start includes the host's chunking. */
    struct TimingHook
    {
        virtual ~TimingHook() = default;
        virtual juce::int64 getBlockStart() const noexcept = 0;
        virtual juce::AudioPlayHead::PositionInfo getPositionAt (juce::int64 sample) const noexcept = 0;
    };
    /** Message thread, before publication or under the chain lock: attaches existing and future plugins. */
    void setTimingHook (TimingHook* hook);

    struct Slot
    {
        std::unique_ptr<juce::AudioPluginInstance> plugin;   // null when the plugin could not be created
        PluginSlotState state;                               // saved description + state (kept for missing plugins)
        std::atomic<bool> bypassed { false };
        std::atomic<bool> faulted { false };    // threw (or produced NaN / Inf) in processBlock, or threw while preparing / loading state: dry from then on
        bool faultReported = false;             // message thread: the operator has been told
        std::atomic<int> busyBlocks { 0 };      // audio thread: blocks in a row its callback lock was busy (a dry pass each)
        bool stallReported = false;             // message thread: the operator has been told about the dry passes
        juce::AudioBuffer<float> scratch;                    // used for bypass and for plugins that need > 2 channels
        int numScratchChannels = 2;

        // Plugin delay compensation (0.9.8): the dry signal of a bypassed (or busy / suspended / faulted) plugin goes
        // through a delay of the plugin's own latency, so switching it on and off does not move the sound in time.
        // The line is sized on the message thread (prepare, a latency change) under the chain lock; the callback
        // reads and writes it.
        std::atomic<int> latency { 0 };          // samples the plugin delays its output by, as it reported last
        juce::AudioBuffer<float> dryDelay;       // 2-channel ring of the recent input: latency + a few blocks
        int dryDelayWrite = 0;                   // audio thread: the ring's write index
        float wetMix = 1.0f;                     // audio thread: 1 = the plugin's output, 0 = the delayed dry signal; ramps when the bypass changes
        int skipped = 0;                         // audio thread: input samples the plugin has not seen (its callback lock was busy, it was suspended): fed to it from the ring, catchUpBlocks per callback, before it runs again - its own time never falls behind the show
        std::atomic<bool> overflow { false };    // the backlog outgrew the ring: the plugin is reset on the message thread (recoverAfterStalls) instead of catching up, dry until then
        std::atomic<bool> resetPending { false }; // the message thread reset the plugin: the callback takes it from there (backlog dropped, delay line primed)
        int prime = 0;                           // audio thread: dry samples still to pass after a reset while the plugin's own delay line fills from the show again

        bool isMissing() const noexcept { return plugin == nullptr; }
    };

    /** Message thread, while not processing: clear the host and plugin delay lines / tails. */
    void resetProcessing() noexcept;

    enum class ResetResult { unsupported, success, failed };
    using ResetHandler = ResetResult (*) (juce::AudioPluginInstance&);
    /** Message thread, while not processing. Only unsupported plugins fall back to ordinary reset(). */
    void resetProcessing (ResetHandler handler) noexcept;

    struct Listener
    {
        virtual ~Listener() = default;
        /** Called (message thread) right before an instance is destroyed: close its editor now. */
        virtual void pluginAboutToBeRemoved (PluginChain&, juce::AudioPluginInstance&) {}
        /** Slots were added, removed, moved or bypassed. */
        virtual void chainChanged (PluginChain&) {}
    };

    /** Creates an instance for a saved slot, or returns null and fills 'error'. */
    using Factory = std::function<std::unique_ptr<juce::AudioPluginInstance> (const PluginSlotState&, juce::String& error)>;

    static constexpr double maxTailSeconds = 10.0;
    static constexpr int maxScratchChannels = 31;   // JUCE's AudioBuffer holds < 32 channel pointers inline (a 32-channel view needs 33 and allocates on the audio thread); a plugin wanting more is refused
    static constexpr int stallBlocks = 200;         // dry passes in a row before the operator hears of a plugin that does not answer
    static constexpr double bypassRampSeconds = 0.005;   // the wet <-> dry crossfade when a bypass switch moves (32 samples at least)

    PluginChain() = default;
    ~PluginChain() override;

    void setListener (Listener* newListener) noexcept { listener = newListener; }

    /** (Re)prepares every plugin for the given rate / block size. Not audio-thread safe. */
    void prepare (double sampleRate, int blockSize);
    double getSampleRate() const noexcept { return sampleRate; }
    int getBlockSize() const noexcept { return blockSize; }

    int getNumSlots() const;
    /** Message thread only; the reference is valid until the chain changes. */
    Slot& getSlot (int index);
    const Slot& getSlot (int index) const;
    /** Invalidates message-thread bindings to a slot or its hosted parameter metadata. */
    juce::uint32 getSlotLayoutVersion() const noexcept { return slotLayoutVersion; }
    juce::uint32 getParameterInfoVersion() const noexcept { return parameterInfoVersion.load (std::memory_order_acquire); }

    /** Takes ownership of a freshly created instance, applies initialState (if any), prepares it
        and inserts it (insertAt == -1 appends). */
    void addPlugin (std::unique_ptr<juce::AudioPluginInstance> plugin, const PluginSlotState& initialState = {}, int insertAt = -1);
    /** Keeps a slot whose plugin is unavailable so its saved state survives the next save. */
    void addMissingSlot (const PluginSlotState& state, int insertAt = -1);
    void removePlugin (int index);
    bool movePlugin (int from, int to);
    /** Bypassed plugins still run (so delays / reverbs keep time) but their output is discarded: the dry signal,
        delayed by the plugin's latency, goes on instead, with a short crossfade either way (no jump in time, no click). */
    void setBypassed (int index, bool shouldBypass);
    void clear();

    /** Captures every slot's description + getStateInformation() as PluginSlotState. Message thread. */
    /** 'complete' (when given) is cleared when a plugin could not report its state: the caller must not treat the
        result as a faithful save. A state that was read updates the slot's cached state. */
    std::vector<PluginSlotState> getStates (bool* complete = nullptr) const;
    /** The same capture for one slot (editor-close checks must not serialise unrelated plugins). Message thread. */
    PluginSlotState getState (int index, bool* complete = nullptr) const;

    /** Replaces the chain from saved states, instantiating through 'factory'. Failed slots are kept as
        missing. Returns one message per failure. */
    juce::StringArray restore (const std::vector<PluginSlotState>& states, const Factory& factory);

    /** True when the slots (count, plugin identity) match 'states'; parameter values and the bypass flags are not
        compared (applyStates sets both). Message thread. Used to decide whether an undo step must rebuild this chain. */
    bool matchesStructure (const std::vector<PluginSlotState>& states) const;
    /** For a chain whose structure matches 'states': pushes each slot's saved state / bypass into the live
        instance (undo of a preset change without rebuilding the instances). */
    void applyStates (const std::vector<PluginSlotState>& states);

    /** Sum of the tails of the active (non-bypassed) plugins in series plus every plugin's latency (in flight on the
        wet or the dry path), clamped to [0, maxTailSeconds]. Any thread. */
    double getTailSeconds() const;
    /** How long a sound fed in now may still come out of the chain, whatever its switches do: every plugin's latency and
        tail, a bypassed one's too (it keeps running, and can be switched back in with what it holds), clamped to
        [0, maxTailSeconds]. Any thread. */
    double getRingSeconds() const noexcept { return (double) ringSecondsCache.load (std::memory_order_relaxed); }
    /** Changes each time the latency / tail figures are worked out again: a plugin added, removed, moved, switched, or
        reporting a change. Any thread. */
    juce::uint32 getCacheVersion() const noexcept { return cacheVersion.load (std::memory_order_acquire); }
    /** Recompute the cached tail (message thread): a plugin may report a longer / shorter tail after a parameter
        change without any structural edit. */
    void refreshTailCache() { updateTailCache(); }
    /** Recompute what the callback reads, from the message thread: the tail, and each plugin's dry delay line when
        the plugin now reports another latency (a limiter's look-ahead changed). Called when a plugin reported a change. */
    void refreshPluginCaches();
    /** Message thread, every UI tick: a plugin whose missed input outgrew its ring (a long stall) is reset - its own
        time starts afresh with the show's - and goes back to its output. Cheap when nothing is pending. */
    void recoverAfterStalls();

    /** True once (since the previous call) when any hosted plugin reported a parameter / state change,
        e.g. the user turned a knob in an editor. Any thread. Used for dirty tracking. */
    bool consumeStateChanged() noexcept { return stateChanged.exchange (false, std::memory_order_acq_rel); }
    /** The names of the plugins that faulted since the previous call (message thread): the operator is told once. */
    juce::StringArray takeNewFaults();
    /** Plugins whose callback lock has been busy for stallBlocks blocks in a row (passed dry meanwhile), once each. */
    juce::StringArray takeNewStalls();
    /** The latency the chain adds, in samples: every live plugin's own, bypassed or not (a bypassed plugin's dry
        signal is delayed by as much). Message thread. */
    int getLatencySamples() const;

    /** Audio thread: processes channels 0-1 of buffer[0, numSamples) in place. */
    void process (juce::AudioBuffer<float>& buffer, int numSamples);

    /** Audio thread, LiveMix: a silent mic skipped this chain. The next process() snaps bypass mixes to the
        current switches under its try-lock, without a crossfade. */
    void markProcessingSkipped() noexcept { resumePending = true; }

    /** Message thread, LiveMix control: a host-side parameter change reaches a VST3's processor - the state a save
        reads - only with its next block (a JUCE-built one while LiveMix sends 'playing'). A mic or aux that is off
        skips its chain, so MixEngine gives a chain that asked one silent block; the next process() clears it. */
    void requestParameterDelivery() noexcept { deliveryPending.store (true, std::memory_order_release); }
    bool isParameterDeliveryPending() const noexcept { return deliveryPending.load (std::memory_order_relaxed); }

private:
    friend struct TransportTestAccess;
    struct PlayHead final : juce::AudioPlayHead
    {
        PlayHead() { position.setTimeInSamples (0); }
        juce::Optional<PositionInfo> getPosition() const override { return position; }
        PositionInfo position;   // written immediately before processBlock; read from inside that call only
    };
    bool prepareSlot (Slot& slot);   // false when the plugin threw (or wants too many channels): the slot is faulted
    void processLocked (juce::AudioBuffer<float>& buffer, int numSamples, juce::int64 blockStart);   // one block of at most the prepared size, the lock held
    void updateTailCache();          // message thread: the tail the callback reads without asking any plugin
    void updateDelayLines();         // message thread, under the lock: each slot's dry delay follows the plugin's latency
    static void sizeDelayLine (Slot& slot, int latency, int blockSize);   // (re)allocates and clears - never on the audio thread
    static void delayDryInPlace (Slot& slot, juce::AudioBuffer<float>& dry, int numSamples) noexcept;   // audio thread: records channels 0-1 in the slot's ring and, when the plugin has latency, replaces them with the delayed signal
    bool catchUpSkipped (Slot& slot, int budgetSamples, juce::int64 blockStart) noexcept;   // audio thread, the plugin's callback lock held: feeds it up to 'budgetSamples' of the input it missed; false when it faulted doing so
    void noteSkipped (Slot& slot, int numSamples) noexcept;         // audio thread: the plugin did not see this block (it is in the ring); flags an overflow when the ring cannot hold the backlog
    static constexpr int ringBlocks = 8;         // the ring holds latency + this many blocks: a stall of that many blocks is caught up in full
    static constexpr int catchUpBlocks = 2;      // missed input fed per callback (so a callback runs the plugin three times at most): a backlog drains by one block per callback
    void markFaulted (Slot& slot) noexcept;
    static bool isFinite (const juce::AudioBuffer<float>& buffer, int numSamples) noexcept;
    void clearSlots (bool notify);   // the destructor clears without chainChanged (pluginAboutToBeRemoved still closes editors)
    void insertSlot (std::unique_ptr<Slot> slot, int insertAt);
    void destroySlot (std::unique_ptr<Slot> slot);
    void notifyChanged (bool parameterLayoutChanged = true);

    void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override;
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override;

    mutable juce::CriticalSection lock;      // guards 'slots' between the audio thread and edits
    TimingHook* timingHook = nullptr;
    PlayHead playHead;                       // outlives all attached plugins, including retired slots
    std::vector<std::unique_ptr<Slot>> slots;
    std::atomic<int> slotCount { 0 };        // slots.size(), for getNumSlots() from any thread without the lock
    juce::MidiBuffer midi;
    double sampleRate = 44100.0;
    int blockSize = 512;
    int bypassRampSamples = 220;             // bypassRampSeconds at the prepared rate
    bool resumePending = false;              // audio thread: LiveMix skipped a silent mic; consumed under the process try-lock
    std::atomic<bool> deliveryPending { false };   // LiveMix control set a VST3 value; cleared by a block that runs the chain
    Listener* listener = nullptr;
    std::atomic<bool> stateChanged { false };
    juce::uint32 slotLayoutVersion = 0;  // message thread
    std::atomic<juce::uint32> parameterInfoVersion { 0 };  // a plugin may announce a new display format from any thread
    std::atomic<bool> faultRaised { false };   // a slot faulted since takeNewFaults()
    std::atomic<bool> stallRaised { false };   // a slot crossed stallBlocks since takeNewStalls()
    std::atomic<bool> overflowRaised { false };   // a slot's backlog outgrew its ring: recoverAfterStalls() has work
    std::atomic<float> tailSecondsCache { 0.0f };   // getTailSeconds() for the audio thread
    std::atomic<float> ringSecondsCache { 0.0f };   // getRingSeconds() for the audio thread
    std::atomic<juce::uint32> cacheVersion { 0 };   // bumped by every updateTailCache()

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginChain)
};

} // namespace gocue
