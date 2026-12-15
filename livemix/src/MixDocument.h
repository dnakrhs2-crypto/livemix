#pragma once

#include "MixEngine.h"
#include "MixModel.h"

#include <atomic>
#include <functional>
#include <map>
#include <optional>

namespace gocue::livemix
{

struct PluginSet;
class MuteGroups;

/** The open session: the model, its file, the dirty flag, and every edit (each one also reaches the engine live).
    Structure changes (channels / auxes / FX added, removed, reordered, a file loaded) fire onStructureChanged; value changes
    fire onValueChanged. Both on the message thread. */
class MixDocument
{
public:
    explicit MixDocument (MixEngine& engine);

    MixSession& getSession() noexcept { return session; }
    const MixSession& getSession() const noexcept { return session; }
    MixEngine& getEngine() noexcept { return engine; }

    const juce::File& getFile() const noexcept { return file; }
    bool hasFile() const noexcept { return file != juce::File(); }
    bool isDirty() const noexcept { return dirty.load (std::memory_order_acquire); }   // any thread (the updater asks from its own)
    juce::String getDisplayName() const;
    /** Runtime identity of this opening of the session. Message thread only; never written to the session file. */
    juce::Uuid getSessionGeneration() const noexcept { return sessionGeneration; }

    /** A blank session (one mic channel, one FX channel). */
    void newSession();
    /** Puts the session into the engine's graph. The constructor does not: nothing reaches the outputs until the
        saved session (or a new one) is really in. */
    void applyToEngine();
    /** A session went into the engine at least once (a startup whose every load failed still needs one). */
    bool hasAppliedGraph() const noexcept { return graphApplied; }
    /** 'warnings' gets what the parser had to skip; plugin restore errors go to 'pluginErrors' (or to 'warnings' when null). */
    juce::Result load (const juce::File& file, juce::StringArray* warnings = nullptr, juce::StringArray* pluginErrors = nullptr);
    juce::Result save (const juce::File& file);
    /** To the current file. An optional complete snapshot from the immediately preceding checkPluginStates can
        be reused in this same message-thread call; never retain it across user actions or a message-loop turn. */
    juce::Result saveIfPossible (const MixSession* captureForSave = nullptr);

    // structure
    juce::Uuid addChannel();
    void removeChannel (const juce::Uuid& id);
    juce::Uuid addAux();   // null at maxAux
    void removeAux (const juce::Uuid& id);   // also clears mic sends to this aux
    juce::Uuid addFx();
    void removeFx (const juce::Uuid& id);

    // values (applied to the engine at once)
    void renameChannel (const juce::Uuid& id, const juce::String& name);
    void setChannelOn (const juce::Uuid& id, bool on);
    void setAllChannelsOn (bool on);
    void setChannelMuteGroup (const juce::Uuid& id, bool inGroup);   // the mark; MuteGroups applies the state
    void setChannelInput (const juce::Uuid& id, int first, bool stereo);
    void setChannelAuxSend (const juce::Uuid& channelId, const juce::Uuid& auxId, bool send);
    void renameAux (const juce::Uuid& id, const juce::String& name);
    void setAuxOn (const juce::Uuid& id, bool on);
    void setAuxMono (const juce::Uuid& id, bool mono);
    void setAuxOutput (const juce::Uuid& id, const MixOutput& output);
    void setAuxPan (const juce::Uuid& id, double pan);
    void setChannelOutput (const juce::Uuid& id, const MixOutput& output);
    void setChannelPan (const juce::Uuid& id, double pan);
    void setSend (const juce::Uuid& channelId, const juce::Uuid& fxId, double amount, bool pre);
    void renameFx (const juce::Uuid& id, const juce::String& name);
    void setFxReturn (const juce::Uuid& id, double amount);
    void setFxMono (const juce::Uuid& id, bool mono);
    void setFxOn (const juce::Uuid& id, bool on);
    void setFxMuteGroup (const juce::Uuid& id, bool inGroup);
    void setFxOutput (const juce::Uuid& id, const MixOutput& output);
    void setMasterOutput (int first);
    void setSendToObs (bool enabled);   // per-session preference

    /** A mic channel's plugin groups (null channelId selects the master): made, dropped, their members picked among the chain's slots
        (by slot id), and switched off / on - off bypasses every member in the live chain at once. */
    int addPluginGroup (const juce::Uuid& channelId);   // the new group's index, or -1 with maxPluginGroups there already
    void removePluginGroup (const juce::Uuid& channelId, int group);   // an OFF group's members come back on
    void setPluginGroupMember (const juce::Uuid& channelId, int group, const juce::Uuid& slotId, bool member);   // joining an OFF group switches the plugin off at once, leaving it switches it on
    void setPluginGroupOff (const juce::Uuid& channelId, int group, bool off);
    int liveMemberCount (const juce::Uuid& channelId, const MixPluginGroup& group) const;
    int addMasterPluginGroup() { return addPluginGroup (juce::Uuid::null()); }
    void removeMasterPluginGroup (int group) { removePluginGroup (juce::Uuid::null(), group); }
    void setMasterPluginGroupMember (int group, const juce::Uuid& slotId, bool member) { setPluginGroupMember (juce::Uuid::null(), group, slotId, member); }
    void setMasterPluginGroupOff (int group, bool off) { setPluginGroupOff (juce::Uuid::null(), group, off); }
    /** Sets the same numbered group (0-based) on every mic channel that has one, with one value announcement.
        Returns how many channels have that group (0: nothing happened). */
    int setGroupOffOnEveryChannel (int group, bool off);
    /** The same numbered group on every mic channel that has one, for the global hotkey: a group that is on
        anywhere switches them all off, otherwise they all come on. Returns how many channels have that group
        (0: nothing happened) and, in 'switchedOff', which way they went. */
    int toggleGroupOnEveryChannel (int group, bool& switchedOff);

    /** Live recall only. The caller has already resolved group bypass for every incoming slot. */
    juce::StringArray replacePluginChain (PluginChain& chain, const std::vector<PluginSlotState>& states, const MuteGroups* mutes);

    /** Replaces a live mic/aux/FX/master chain. Mic/master groups and mic sends
        follow the set's optional data; all edits, including chain listener calls, announce once. */
    juce::StringArray applyPluginSet (PluginChain& chain, const PluginSet& set, const MuteGroups* mutes = nullptr);

    void setSessionName (const juce::String& name);
    void setDeviceInfo (const MixDevice& device);

    /** A plugin chain was edited live (the engine is the truth): the file is out of date. 'refreshViews' false is for
        a parameter turned in a plugin editor: the views need no refresh, only the dirty state (announced once). */
    void markDirty (bool refreshViews = true);
    /** Holds the value announcements while several edits go in together, and makes the one announcement they add up
        to when the last holder goes. Message thread; the chain listeners' markDirty() is held by it too. */
    class ValueBatch
    {
    public:
        explicit ValueBatch (MixDocument& d) : document (d) { ++document.heldValueNotifications; }
        ~ValueBatch()
        {
            if (--document.heldValueNotifications == 0 && std::exchange (document.valueNotificationHeld, false))
                document.notifyValue();
        }

    private:
        MixDocument& document;
        JUCE_DECLARE_NON_COPYABLE (ValueBatch)
    };
    /** The operator discarded unsaved changes (a save that failed on quit, then "discard and continue"): the session
        is no longer dirty, so the shutdown save does not bring the discarded edits back. */
    void discardUnsavedChanges() noexcept { pluginEditsDiscarded = true; dirty.store (false, std::memory_order_release); }
    /** Asks every chain whether a plugin reported a parameter / state change since the last poll; true (and dirty)
        when one did. The timer polls; anything that decides on the dirty state asks first. */
    bool pollPluginEdits();
    /** Message thread, at save/leave boundaries only: compare a complete live capture with the last file written
        or loaded, never the chain's read cache. True means a difference was found and the document is dirty. */
    bool checkPluginStates (std::optional<MixSession>* captureForSave = nullptr);
    /** Editor close: capture only this instance. Missing/retired instances and failed reads change nothing. */
    bool checkPluginState (juce::AudioPluginInstance& plugin);

    std::function<void()> onStructureChanged;
    std::function<void()> onValueChanged;
    /** Runtime bypass repair only: refresh the chain views without announcing a document edit. */
    std::function<void (PluginChain&)> onChainRuntimeChanged;

private:
    juce::Result save (const juce::File& file, const MixSession* captureForSave);
    bool bypassSlot (const juce::Uuid& channelId, const juce::Uuid& slotId, bool bypass);   // true when the live slot's bypass changed
    std::vector<MixPluginGroup>* pluginGroupsFor (const juce::Uuid& channelId);
    PluginChain* groupChain (const juce::Uuid& channelId) const;
    bool liveChainHas (const juce::Uuid& channelId, const juce::Uuid& slotId) const;
    void structureChanged();   // an edit: dirty, then announced
    void valueChanged();
    void notifyStructure();    // announced only (a load / a new session are clean)
    void notifyValue();

    friend class ValueBatch;

    MixEngine& engine;
    MixSession session;
    std::map<juce::Uuid, std::vector<PluginSlotState>> savedPluginStates; // chain id, then stable slot id (presets can share ids across chains)
    bool pluginEditsDiscarded = false; // survives late plugin notifications and the shutdown save; a new edit rearms it
    juce::Uuid sessionGeneration;   // Uuid's default constructor creates a fresh non-null identity
    juce::File file;
    std::atomic<bool> dirty { false };
    bool graphApplied = false;
    bool repairingGroupBypass = false;  // equal-value repair: the per-slot chain listener must not mark an edit
    int heldValueNotifications = 0;      // > 0: a ValueBatch is open
    bool valueNotificationHeld = false;  // something asked to announce while it was
};

} // namespace gocue::livemix
