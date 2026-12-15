#include "Localisation.h"
#include "MixDocument.h"

#include "MuteGroups.h"
#include "PluginSet.h"

#include <pluginterfaces/vst/ivstcomponent.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

namespace gocue::livemix
{

namespace
{
    std::map<juce::Uuid, std::vector<PluginSlotState>> pluginStates (const MixSession& session)
    {
        std::map<juce::Uuid, std::vector<PluginSlotState>> result;
        result.emplace (juce::Uuid::null(), session.master.chain);
        for (const auto& channel : session.channels)
            result.emplace (channel.id, channel.chain);
        for (const auto& aux : session.auxes)
            result.emplace (aux.id, aux.chain);
        for (const auto& fx : session.fx)
            result.emplace (fx.id, fx.chain);
        return result;
    }

    bool matchesSavedPlugin (const PluginSlotState& live, const std::vector<PluginSlotState>& saved)
    {
        const auto found = std::find_if (saved.begin(), saved.end(), [&] (const PluginSlotState& s) { return s.slotId == live.slotId; });
        return found != saved.end() && found->format == live.format && found->fileOrIdentifier == live.fileOrIdentifier
            && found->uniqueId == live.uniqueId && found->bypassed == live.bypassed && found->stateBase64 == live.stateBase64;
    }

    MixSession defaultSession (const MixEngine& engine)
    {
        MixSession fresh;   // no name: an unsaved session is "새 세션", and once saved it goes by its file
        if (engine.isDeviceRunning())
            fresh.device = engine.getOpenDevice();
        fresh.addFx (tr ("리버브"));
        fresh.addChannel();
        return fresh;
    }

    /** A file written before 0.8.0 says nothing about who chose its name, and LiveMix used to put one there itself:
        the name it gave the first session ("기본 세션"), the blank session's ("새 세션"), or the file's own name, copied
        in by "다른 이름으로 저장". Keeping those is what made a session renamed by save-as go on showing "기본 세션".
        Read once as the file is opened: a name that reads like one of LiveMix's own is dropped, anything else is the
        operator's and is marked as chosen. A file written from 0.8.0 on with a name the operator chose carries
        nameChosen and never comes through here; one with no name of its own does, and has nothing to lose. */
    void settleNameOfAnOlderFile (MixSession& session, const juce::File& file)
    {
        const auto name = session.name.trim();
        const bool liveMixGaveIt = name.isEmpty()
                                   || name == file.getFileNameWithoutExtension()
                                   || name == juce::String::fromUTF8 ("새 세션")
                                   || name == juce::String::fromUTF8 ("기본 세션");

        if (liveMixGaveIt)
            session.name.clear();

        session.nameChosen = ! liveMixGaveIt;
    }
}

MixDocument::MixDocument (MixEngine& e) : engine (e)
{
    // the model only: the graph stays empty until a session is applied, so no raw microphone reaches the outputs
    // while the saved session (and its plugins) is still loading
    session = defaultSession (engine);
    savedPluginStates = pluginStates (session);
}

void MixDocument::applyToEngine()
{
    if (PluginHost::isSafeMode()) session.master.sendToObs = false;
    engine.applySession (session, nullptr, true);
    engine.setObsEnabled (session.master.sendToObs);
    graphApplied = true;
    notifyStructure();   // the views (and the chain listeners that close a removed plugin's editor) learn of the graph
}

juce::String MixDocument::getDisplayName() const
{
    if (session.name.isNotEmpty())
        return session.name;

    return hasFile() ? file.getFileNameWithoutExtension() : tr ("새 세션");
}

void MixDocument::newSession()
{
    engine.setObsEnabled (false);
    session = defaultSession (engine);
    sessionGeneration = juce::Uuid();
    file = juce::File();
    savedPluginStates = pluginStates (session);
    pluginEditsDiscarded = false;
    dirty = false;
    engine.applySession (session, nullptr, true);
    graphApplied = true;
    notifyStructure();
    notifyValue();   // the window title and the values shown
}

juce::Result MixDocument::load (const juce::File& newFile, juce::StringArray* warnings, juce::StringArray* pluginErrors)
{
    MixSession loaded;
    const auto result = MixSession::load (newFile, loaded, warnings);

    if (result.failed())
    {
        // "버리고 계속" was for leaving this session: the open failed, the session stays, and the plugin edits made in
        // it from now on (and at the next boundary check) count again - otherwise they would never be saved
        pluginEditsDiscarded = false;
        return result;
    }

    engine.setObsEnabled (false);
    session = std::move (loaded);
    savedPluginStates = pluginStates (session);
    pluginEditsDiscarded = false;
    if (PluginHost::isSafeMode()) session.master.sendToObs = false;
    sessionGeneration = juce::Uuid();
    file = newFile;
    if (! session.nameChosen)
        settleNameOfAnOlderFile (session, file);   // a file from before 0.8.0 (or one with no name of its own)
    // Older files can have an active member in an OFF group. Keep the file snapshot above
    // for comparisons, but give the new graph the effective bypass from its very first block.
    bool corrected = false;
    const auto applyGroups = [&] (auto& owner)
    {
        for (auto& slot : owner.chain)
            if (! slot.bypassed && heldOffByGroup (owner.pluginGroups, slot.slotId))
            {
                slot.bypassed = true;
                corrected = true;
            }
    };
    for (auto& channel : session.channels) applyGroups (channel);
    applyGroups (session.master);
    dirty = corrected;
    juce::StringArray restoreErrors;
    engine.applySession (session, &restoreErrors, true);
    engine.setObsEnabled (session.master.sendToObs);
    graphApplied = true;

    if (pluginErrors != nullptr)
        pluginErrors->addArray (restoreErrors);
    else if (warnings != nullptr)
        warnings->addArray (restoreErrors);

    notifyStructure();
    notifyValue();   // the window title (it listens to value changes only) and the values shown
    return juce::Result::ok();
}

juce::Result MixDocument::save (const juce::File& newFile)
{
    return save (newFile, nullptr);
}

juce::Result MixDocument::save (const juce::File& newFile, const MixSession* captureForSave)
{
    // the name is left exactly as it is: a session with none goes by whatever file it is saved into, and one the
    // operator typed is theirs whatever the file is called (a save that fails then has nothing to undo)
    for (int attempt = 0;; ++attempt)
    {
        const bool edited = pollPluginEdits(); // an edit since the boundary capture needs a fresh read

        const bool reuse = attempt == 0 && ! edited && captureForSave != nullptr
            && std::all_of (session.channels.begin(), session.channels.end(), [&] (const MixChannel& c) { return captureForSave->findChannel (c.id) != nullptr; })
            && std::all_of (session.auxes.begin(), session.auxes.end(), [&] (const MixAux& a) { return captureForSave->findAux (a.id) != nullptr; })
            && std::all_of (session.fx.begin(), session.fx.end(), [&] (const MixFx& f) { return captureForSave->findFx (f.id) != nullptr; });
        if (reuse)
        {
            for (auto& c : session.channels) c.chain = captureForSave->findChannel (c.id)->chain;
            for (auto& a : session.auxes) a.chain = captureForSave->findAux (a.id)->chain;
            for (auto& f : session.fx) f.chain = captureForSave->findFx (f.id)->chain;
            session.master.chain = captureForSave->master.chain;
        }
        else if (! engine.captureLivePluginStates (session))
            return juce::Result::fail (tr ("플러그인 설정을 읽지 못해 저장하지 않았습니다 (플러그인이 오류를 냈습니다). 다시 시도하거나 그 플러그인을 체인에서 빼세요."));

        session.sanitise();
        const auto result = session.save (newFile);

        if (result.failed())
            return result;

        file = newFile;
        savedPluginStates = pluginStates (session); // only after this write succeeded, even if a later retry fails
        pluginEditsDiscarded = false;
        dirty = false;

        // an edit that arrived during the capture / write is not in the file: written again, twice at most (a knob
        // being turned right now keeps the document dirty, and the title says so)
        if (! pollPluginEdits())
            break;

        if (attempt >= 2)
        {
            // three writes and a knob is still moving: the file is a moment behind, and the document says so
            dirty = true;
            notifyValue();
            return juce::Result::fail (tr ("저장하는 동안 플러그인 값이 계속 바뀌어 마지막 변경이 파일에 없습니다. 잠시 뒤 다시 저장해 주세요."));
        }
    }

    notifyValue();   // the title and the views
    return juce::Result::ok();
}

juce::Result MixDocument::saveIfPossible (const MixSession* captureForSave)
{
    if (! hasFile())
        return juce::Result::fail (tr ("저장할 파일이 정해지지 않았습니다"));

    return save (file, captureForSave);
}

//==============================================================================
juce::Uuid MixDocument::addChannel()
{
    const int index = session.addChannel();

    if (index < 0)
        return juce::Uuid::null();

    engine.applySession (session);
    structureChanged();
    return session.channels[(size_t) index].id;
}

void MixDocument::removeChannel (const juce::Uuid& id)
{
    session.removeChannel (id);
    engine.applySession (session);
    structureChanged();
}

juce::Uuid MixDocument::addAux()
{
    const int index = session.addAux();
    if (index < 0)
        return juce::Uuid::null();

    engine.applySession (session);
    structureChanged();
    return session.auxes[(size_t) index].id;
}

void MixDocument::removeAux (const juce::Uuid& id)
{
    if (session.findAux (id) == nullptr)
        return;
    session.removeAux (id);
    engine.applySession (session);
    structureChanged();
}

void MixDocument::setChannelAuxSend (const juce::Uuid& channelId, const juce::Uuid& auxId, bool send)
{
    auto* c = session.findChannel (channelId);
    if (c == nullptr || session.findAux (auxId) == nullptr)
        return;
    const auto found = std::find (c->auxSends.begin(), c->auxSends.end(), auxId);
    if ((found != c->auxSends.end()) == send)
        return;
    if (send)
        c->auxSends.push_back (auxId);
    else
        c->auxSends.erase (std::remove (c->auxSends.begin(), c->auxSends.end(), auxId), c->auxSends.end());
    engine.setChannelAuxSend (channelId, auxId, send);
    valueChanged();
}

juce::Uuid MixDocument::addFx()
{
    const int index = session.addFx();

    if (index < 0)
        return juce::Uuid::null();

    engine.applySession (session);
    structureChanged();
    return session.fx[(size_t) index].id;
}

void MixDocument::removeFx (const juce::Uuid& id)
{
    session.removeFx (id);
    engine.applySession (session);
    structureChanged();
}

//==============================================================================
void MixDocument::renameChannel (const juce::Uuid& id, const juce::String& name)
{
    if (auto* c = session.findChannel (id))
    {
        c->name = name.trim().isNotEmpty() ? name.trim() : c->name;
        valueChanged();
    }
}

void MixDocument::setChannelOn (const juce::Uuid& id, bool on)
{
    if (auto* c = session.findChannel (id))
    {
        c->on = on;
        engine.setChannelOn (id, on);
        valueChanged();
    }
}

void MixDocument::setAllChannelsOn (bool on)
{
    for (auto& c : session.channels)
    {
        c.on = on;
        engine.setChannelOn (c.id, on);
    }

    valueChanged();
}

void MixDocument::setChannelInput (const juce::Uuid& id, int first, bool stereo)
{
    if (auto* c = session.findChannel (id))
    {
        c->inputFirst = juce::jlimit (0, MixSession::maxDeviceChannels - (stereo ? 2 : 1), first);
        c->stereo = stereo;
        engine.setChannelInput (id, c->inputFirst, stereo);
        valueChanged();
    }
}

void MixDocument::renameAux (const juce::Uuid& id, const juce::String& name)
{
    if (auto* a = session.findAux (id))
    {
        const auto trimmed = name.trim();
        if (trimmed.isEmpty() || trimmed == a->name)
            return;
        a->name = trimmed;
        structureChanged();
    }
}

void MixDocument::setAuxOn (const juce::Uuid& id, bool on)
{
    if (auto* a = session.findAux (id))
    {
        if (a->on == on)
            return;
        a->on = on;
        engine.setAuxOn (id, on);
        valueChanged();
    }
}

void MixDocument::setAuxMono (const juce::Uuid& id, bool mono)
{
    if (auto* a = session.findAux (id))
    {
        if (a->mono == mono)
            return;
        a->mono = mono;
        a->output.directFirst = juce::jlimit (0, MixSession::maxDeviceChannels - (mono ? 1 : 2), a->output.directFirst);
        if (! mono)
            a->output.directFirst -= a->output.directFirst % 2;
        engine.setAuxMono (id, mono);
        engine.setAuxOutput (id, a->output);
        valueChanged();
    }
}

void MixDocument::setAuxOutput (const juce::Uuid& id, const MixOutput& output)
{
    if (auto* a = session.findAux (id))
    {
        a->output = output;
        a->output.directFirst = juce::jlimit (0, MixSession::maxDeviceChannels - (a->mono ? 1 : 2), output.directFirst);
        engine.setAuxOutput (id, a->output);
        valueChanged();
    }
}

void MixDocument::setAuxPan (const juce::Uuid& id, double pan)
{
    if (auto* a = session.findAux (id))
    {
        pan = juce::jlimit (-1.0, 1.0, std::isfinite (pan) ? pan : 0.0);
        if (a->pan == pan)
            return;
        a->pan = pan;
        engine.setAuxPan (id, pan);
        valueChanged();
    }
}

void MixDocument::setChannelOutput (const juce::Uuid& id, const MixOutput& output)
{
    if (auto* c = session.findChannel (id))
    {
        c->output = output;
        c->output.directFirst = juce::jlimit (0, MixSession::maxDeviceChannels - 2, output.directFirst);
        engine.setChannelOutput (id, c->output);
        valueChanged();
    }
}

void MixDocument::setChannelPan (const juce::Uuid& id, double pan)
{
    if (auto* c = session.findChannel (id))
    {
        pan = juce::jlimit (-1.0, 1.0, std::isfinite (pan) ? pan : 0.0);

        if (c->pan == pan)
            return;

        c->pan = pan;
        engine.setChannelPan (id, pan);
        valueChanged();
    }
}

void MixDocument::setSend (const juce::Uuid& channelId, const juce::Uuid& fxId, double amount, bool pre)
{
    if (auto* c = session.findChannel (channelId))
    {
        auto& s = session.sendFor (*c, fxId);
        s.amount = juce::jlimit (0.0, 1.0, amount);
        s.pre = pre;
        engine.setSend (channelId, fxId, s.amount, pre);
        valueChanged();
    }
}

void MixDocument::renameFx (const juce::Uuid& id, const juce::String& name)
{
    if (auto* f = session.findFx (id))
    {
        f->name = name.trim().isNotEmpty() ? name.trim() : f->name;
        valueChanged();
    }
}

void MixDocument::setFxReturn (const juce::Uuid& id, double amount)
{
    if (auto* f = session.findFx (id))
    {
        f->returnAmount = juce::jlimit (0.0, 1.0, amount);
        engine.setFxReturn (id, f->returnAmount);
        valueChanged();
    }
}

void MixDocument::setFxMono (const juce::Uuid& id, bool mono)
{
    if (auto* f = session.findFx (id))
    {
        f->mono = mono;
        engine.setFxMono (id, mono);
        valueChanged();
    }
}

void MixDocument::setFxOn (const juce::Uuid& id, bool on)
{
    if (auto* f = session.findFx (id))
    {
        f->on = on;
        engine.setFxOn (id, on);
        valueChanged();
    }
}

void MixDocument::setChannelMuteGroup (const juce::Uuid& id, bool inGroup)
{
    if (auto* c = session.findChannel (id))
    {
        c->muteGroup = inGroup;
        valueChanged();
    }
}

void MixDocument::setFxMuteGroup (const juce::Uuid& id, bool inGroup)
{
    if (auto* f = session.findFx (id))
    {
        f->muteGroup = inGroup;
        valueChanged();
    }
}

void MixDocument::setFxOutput (const juce::Uuid& id, const MixOutput& output)
{
    if (auto* f = session.findFx (id))
    {
        f->output = output;
        f->output.directFirst = juce::jlimit (0, MixSession::maxDeviceChannels - 2, output.directFirst);
        engine.setFxOutput (id, f->output);
        valueChanged();
    }
}

void MixDocument::setMasterOutput (int first)
{
    session.master.outputFirst = juce::jlimit (0, MixSession::maxDeviceChannels - 2, first);
    engine.setMasterOutput (session.master.outputFirst);
    valueChanged();
}

void MixDocument::setSendToObs (bool enabled)
{
    engine.setObsEnabled (enabled);
    if (session.master.sendToObs == enabled)
        return;

    session.master.sendToObs = enabled;
    valueChanged();
}

std::vector<MixPluginGroup>* MixDocument::pluginGroupsFor (const juce::Uuid& channelId)
{
    if (channelId.isNull()) return &session.master.pluginGroups;
    if (auto* channel = session.findChannel (channelId)) return &channel->pluginGroups;
    return nullptr;
}

PluginChain* MixDocument::groupChain (const juce::Uuid& channelId) const
{
    return channelId.isNull() ? &engine.getMasterChain() : engine.getChannelChain (channelId);
}

int MixDocument::addPluginGroup (const juce::Uuid& channelId)
{
    auto* groups = pluginGroupsFor (channelId);

    if (groups == nullptr || (int) groups->size() >= MixSession::maxPluginGroups)
        return -1;

    const ValueBatch batch (*this);
    groups->push_back ({});
    valueChanged();
    return (int) groups->size() - 1;
}

void MixDocument::removePluginGroup (const juce::Uuid& channelId, int group)
{
    auto* groups = pluginGroupsFor (channelId);

    if (groups == nullptr || group < 0 || group >= (int) groups->size())
        return;

    const ValueBatch batch (*this);
    const auto removed = std::move ((*groups)[(size_t) group]);
    groups->erase (groups->begin() + group);
    if (removed.off)
        for (const auto& slotId : removed.slots)
            bypassSlot (channelId, slotId, heldOffByGroup (*groups, slotId));
    valueChanged();
}

void MixDocument::setPluginGroupMember (const juce::Uuid& channelId, int group, const juce::Uuid& slotId, bool member)
{
    auto* groups = pluginGroupsFor (channelId);

    if (groups == nullptr || group < 0 || group >= (int) groups->size() || slotId.isNull())
        return;

    auto& g = (*groups)[(size_t) group];
    const auto it = std::find (g.slots.begin(), g.slots.end(), slotId);
    const ValueBatch batch (*this);

    if (member && it == g.slots.end())
    {
        if (! liveChainHas (channelId, slotId))
            return;   // a row of a plugin removed meanwhile (the window's list follows a little later): not a member

        g.slots.push_back (slotId);

        if (g.off)
            bypassSlot (channelId, slotId, true);
    }
    else if (! member && it != g.slots.end())
    {
        g.slots.erase (it);

        if (g.off)
            bypassSlot (channelId, slotId, heldOffByGroup (*groups, slotId));
    }
    else
    {
        return;
    }

    valueChanged();
}

void MixDocument::setPluginGroupOff (const juce::Uuid& channelId, int group, bool off)
{
    auto* groups = pluginGroupsFor (channelId);

    if (groups == nullptr || group < 0 || group >= (int) groups->size())
        return;

    auto& g = (*groups)[(size_t) group];
    const bool changed = g.off != off;
    if (! changed && ! off)
        return;   // a repeated ON leaves manual bypass alone, including in an all-mics command

    const ValueBatch batch (*this);
    g.off = off;

    bool runtimeChanged = false;
    {
        // The original per-slot API notifies its listener. Equal-value repairs only restore the
        // group's existing intent, so those notifications must not turn a protocol no-op into an edit.
        const juce::ScopedValueSetter<bool> repairScope (repairingGroupBypass, ! changed);
        for (const auto& slotId : g.slots)
            if (bypassSlot (channelId, slotId, heldOffByGroup (*groups, slotId)))
                runtimeChanged = true;
    }

    if (changed)
        valueChanged();
    else if (runtimeChanged)
    {
        // Compare just this group's bypass flags. Reading plugin state here can itself change it.
        const auto saved = savedPluginStates.find (channelId);
        if (! pluginEditsDiscarded && saved != savedPluginStates.end()
            && std::any_of (saved->second.begin(), saved->second.end(), [&] (const auto& slot)
                { return ! slot.bypassed && g.contains (slot.slotId) && liveChainHas (channelId, slot.slotId); }))
            valueChanged();
        else if (onChainRuntimeChanged)
            if (auto* chain = groupChain (channelId))
                onChainRuntimeChanged (*chain);
    }
}

int MixDocument::liveMemberCount (const juce::Uuid& channelId, const MixPluginGroup& group) const
{
    int count = 0;
    if (const auto* chain = groupChain (channelId))
        for (int i = 0; i < chain->getNumSlots(); ++i)
            if (group.contains (chain->getSlot (i).state.slotId))
                ++count;
    return count;
}

bool MixDocument::liveChainHas (const juce::Uuid& channelId, const juce::Uuid& slotId) const
{
    const auto* chain = groupChain (channelId);

    if (chain == nullptr)
        return false;

    for (int i = 0; i < chain->getNumSlots(); ++i)
        if (chain->getSlot (i).state.slotId == slotId)
            return true;

    return false;
}

bool MixDocument::bypassSlot (const juce::Uuid& channelId, const juce::Uuid& slotId, bool bypass)
{
    auto* chain = groupChain (channelId);

    if (chain == nullptr)
        return false;

    for (int i = 0; i < chain->getNumSlots(); ++i)
        if (chain->getSlot (i).state.slotId == slotId)
        {
            if (chain->getSlot (i).bypassed.load() != bypass)
            {
                chain->setBypassed (i, bypass);
                return true;
            }

            return false;
        }

    return false;
}

int MixDocument::setGroupOffOnEveryChannel (int group, bool off)
{
    if (group < 0 || group >= MixSession::maxPluginGroups)
        return 0;

    std::vector<juce::Uuid> channels;

    for (const auto& c : session.channels)
        if (group < (int) c.pluginGroups.size())
            channels.push_back (c.id);

    if (channels.empty())
        return 0;

    {
        // one operation is one edit: the cards, the groups window and the Stream Deck never see half of it (each
        // bypassed plugin would otherwise announce again through the chain listener's markDirty)
        const ValueBatch batch (*this);

        for (const auto& id : channels)
            setPluginGroupOff (id, group, off);   // each one bypasses its own members (and leaves those another OFF group holds)
    }

    return (int) channels.size();
}

int MixDocument::toggleGroupOnEveryChannel (int group, bool& switchedOff)
{
    if (group < 0 || group >= MixSession::maxPluginGroups)
        return 0;

    bool anyOn = false;

    for (const auto& c : session.channels)
        if (group < (int) c.pluginGroups.size())
            anyOn = anyOn || ! c.pluginGroups[(size_t) group].off;

    // one group still running anywhere means the key switches them off: the first press always does something
    switchedOff = anyOn;
    return setGroupOffOnEveryChannel (group, anyOn);
}

namespace
{
    // A sleeping chain can still hold audio from before it was switched off.
    // The FX and master chains process every block, even with a muted return.
    bool isRunning (const MixSession& session, MixEngine& engine, PluginChain& chain, const MuteGroups* mutes)
    {
        for (const auto& channel : session.channels)
            if (engine.getChannelChain (channel.id) == &chain)
                return channel.on && ! engine.areAllChannelsMuted()
                    && (! channel.muteGroup || (mutes != nullptr && ! mutes->mutes (channel)));
        for (const auto& aux : session.auxes)
            if (engine.getAuxChain (aux.id) == &chain)
                return aux.on;
        return &engine.getMasterChain() == &chain || std::any_of (session.fx.begin(), session.fx.end(),
            [&] (const MixFx& fx) { return engine.getFxChain (fx.id) == &chain; });
    }

    // On Windows the scanner registers the bundle, but JUCE records the loaded DLL
    // in the instance and the preset. Leave a choice of modules to the factory.
    bool sameModule (const juce::File& selected, const juce::File& saved)
    {
        if (selected == saved) return true;
        if (! selected.isDirectory() || ! selected.hasFileExtension (".vst3") || ! saved.isAChildOf (selected))
            return false;

        const auto modules = selected.findChildFiles (juce::File::findFilesAndDirectories, true, "*.vst3",
                                                       juce::File::FollowSymlinks::no);
        return modules.size() == 1 && modules[0] == saved;
    }

    // Each slot must support continuous recall on its own. A delay, for
    // example, must still discard its old audio even if the state matches.
    bool canKeepHistory (juce::AudioPluginInstance& plugin)
    {
        const auto* client = plugin.getVST3Client();
        auto* component = client != nullptr ? client->getIComponentPtr() : nullptr;
        Steinberg::TUID id {};
        if (component == nullptr || component->getControllerClassId (id) != Steinberg::kResultOk)
            return false;

        const auto controller = Steinberg::FUID::fromTUID (id);
        const Steinberg::FUID la2a (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x474C4132);
        const Steinberg::FUID denoise (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x47446E73);
        const Steinberg::FUID limiter (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x474C696D);
        const Steinberg::FUID proQ4 (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x47707134);
        const Steinberg::FUID proC3 (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x47504333);
        const Steinberg::FUID proDS (0xABCDEF01, 0x1234ABCD, 0x53746678, 0x47504453);
        if (controller == la2a || controller == limiter || controller == proC3 || controller == proDS)
            return true;

        // Recall restarts Learn and clears Q4's temporary listening switches.
        // Require every such parameter to be present and off on the live instance.
        std::set<juce::String> required;
        const auto requireOff = [&] (const juce::String& key)
        {
            required.emplace (juce::VST3ClientExtensions::convertJuceParameterId (key));
        };
        if (controller == denoise)
            requireOff ("learn");
        else if (controller == proQ4)
        {
            for (int band = 1; band <= 24; ++band)
            {
                const auto prefix = "band" + juce::String (band);
                requireOff (prefix + "_solo");
                requireOff (prefix + "_dyn_sc_audition");
            }
        }
        else
            return false;

        for (auto* parameter : plugin.getParameters())
            if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (parameter))
                if (required.erase (hosted->getParameterID()) != 0 && hosted->getValue() != 0.0f)
                    return false;
        return required.empty();
    }

    bool sameLiveChain (PluginHost& host, const PluginChain& chain, const std::vector<PluginSlotState>& states)
    {
        if (PluginHost::isSafeMode() || states.empty() || (int) states.size() != chain.getNumSlots()
            || chain.isParameterDeliveryPending())
            return false;

        const auto known = host.getKnownPlugins().getTypes();
        std::vector<std::unique_ptr<juce::XmlElement>> descriptions;
        for (int i = 0; i < chain.getNumSlots(); ++i)
        {
            const auto& slot = chain.getSlot (i);
            const auto& saved = states[(size_t) i];
            if (saved.format != "VST3" || saved.stateBase64.isEmpty() || saved.slotId.isNull()
                || saved.slotId != slot.state.slotId || saved.bypassed != slot.bypassed.load()
                || slot.isMissing() || slot.faulted.load() || slot.plugin->isSuspended()
                || slot.busyBlocks.load() != 0 || slot.overflow.load() || slot.resetPending.load()
                || slot.latency.load() != slot.plugin->getLatencySamples())
                return false;

            // Match PluginHost's first available bundled copy before comparing the live state.
            auto xml = juce::parseXML (saved.descriptionXml);
            juce::PluginDescription description;
            if (! xml || ! description.loadFromXml (*xml) || description.manufacturerName != "gom"
                || ! juce::File::isAbsolutePath (saved.fileOrIdentifier))
                return false;
            const juce::File savedModule (saved.fileOrIdentifier);
            if (! savedModule.existsAsFile()) return false;
            const auto key = PluginHost::keyFor (description);
            for (const auto& type : known)
                if (PluginHost::keyFor (type) == key && host.isBundledPluginFile (type.fileOrIdentifier))
                {
                    const juce::File selected (type.fileOrIdentifier);
                    if (! selected.exists()) continue;
                    if (! sameModule (selected, savedModule)) return false;
                    break;
                }

            try
            {
                if (! canKeepHistory (*slot.plugin)) return false;
            }
            catch (...) { return false; }
            descriptions.push_back (std::move (xml));
        }

        for (int i = 0; i < chain.getNumSlots(); ++i)
        {
            const auto& saved = states[(size_t) i];
            const auto& xml = descriptions[(size_t) i];
            // Read the live VST3 state without taking the chain lock. A failed read can
            // return the old cache, so require a complete capture even if the bytes match.
            bool complete = true;
            const auto live = chain.getState (i, &complete);
            if (! complete || live.stateBase64 != saved.stateBase64 || live.format != saved.format
                || live.name != saved.name || live.uniqueId != saved.uniqueId || live.fileOrIdentifier != saved.fileOrIdentifier)
                return false;

            auto current = juce::parseXML (live.descriptionXml);
            if (! current) return false;
            // JUCE refreshes this timestamp on every query, including the one above.
            current->removeAttribute ("infoUpdateTime");
            xml->removeAttribute ("infoUpdateTime");
            if (! current->isEquivalentTo (xml.get(), true)) return false;
        }
        return true;
    }
}

juce::StringArray MixDocument::replacePluginChain (PluginChain& chain, const std::vector<PluginSlotState>& states, const MuteGroups* mutes)
{
    auto& host = engine.getPluginHost();
    if (isRunning (session, engine, chain, mutes) && sameLiveChain (host, chain, states))
        return {};

    return chain.restore (states, host.makeFactory (engine.getSampleRate(), engine.getBlockSize()));
}

juce::StringArray MixDocument::applyPluginSet (PluginChain& chain, const PluginSet& set, const MuteGroups* mutes)
{
    MixChannel* channel = nullptr;
    for (auto& candidate : session.channels)
        if (engine.getChannelChain (candidate.id) == &chain)
        {
            channel = &candidate;
            break;
        }

    auto* master = &chain == &engine.getMasterChain() ? &session.master : nullptr;
    const auto plan = planPluginSet (set, channel, session.fx, master);
    const ValueBatch batch (*this);
    auto errors = replacePluginChain (chain, plan.plugins, mutes);

    if (channel != nullptr || master != nullptr)
    {
        auto& groups = channel != nullptr ? channel->pluginGroups : master->pluginGroups;
        const auto id = channel != nullptr ? channel->id : juce::Uuid::null();
        if (plan.groups)
        {
            groups = *plan.groups;
            for (auto& group : groups)
            {
                // Check the actual published slots too (restore repairs duplicate/null IDs).
                group.slots.erase (std::remove_if (group.slots.begin(), group.slots.end(), [&] (const auto& slotId)
                {
                    return ! liveChainHas (id, slotId);
                }), group.slots.end());
                if (group.off)
                    for (const auto& slotId : group.slots)
                        bypassSlot (id, slotId, true);
            }
        }
        for (const auto& send : plan.sends.sends)
            setSend (id, send.fx, send.amount, send.pre);
        errors.addArray (plan.sends.warnings);
    }

    markDirty();
    return errors;
}

void MixDocument::setSessionName (const juce::String& name)
{
    session.name = name.trim();
    session.nameChosen = session.name.isNotEmpty();   // cleared: back to going by the file's name
    valueChanged();
}

void MixDocument::setDeviceInfo (const MixDevice& device)
{
    if (session.device.type == device.type && session.device.input == device.input && session.device.output == device.output
        && session.device.bufferSize == device.bufferSize && juce::approximatelyEqual (session.device.sampleRate, device.sampleRate)
        && session.device.sampleFormat == device.sampleFormat)
        return;

    session.device = device;
    valueChanged();
}

void MixDocument::markDirty (bool refreshViews)
{
    if (repairingGroupBypass)
        return;

    pluginEditsDiscarded = false;
    const bool wasDirty = dirty.exchange (true, std::memory_order_acq_rel);

    if (refreshViews || ! wasDirty)
        notifyValue();
}

bool MixDocument::pollPluginEdits()
{
    bool edited = false;
    engine.forEachChain ([&edited] (PluginChain& chain)
    {
        chain.recoverAfterStalls();   // a plugin that stalled longer than its ring holds is reset here, on the message thread

        if (chain.consumeStateChanged())
        {
            chain.refreshPluginCaches();   // a changed tail, a changed latency (look-ahead / oversampling): what the callback reads follows
            edited = true;
        }
    });

    if (edited && ! pluginEditsDiscarded)
        markDirty (false);

    return edited;
}

bool MixDocument::checkPluginStates (std::optional<MixSession>* captureForSave)
{
    if (captureForSave != nullptr)
        captureForSave->reset();
    if (pluginEditsDiscarded)
        return false;

    auto captured = session;
    if (! engine.captureLivePluginStates (captured))
        return false;

    const auto live = pluginStates (captured);
    const bool changed = live.size() != savedPluginStates.size() || std::any_of (live.begin(), live.end(), [&] (const auto& chain)
    {
        const auto saved = savedPluginStates.find (chain.first);
        return saved == savedPluginStates.end() || chain.second.size() != saved->second.size()
            || std::any_of (chain.second.begin(), chain.second.end(), [&] (const PluginSlotState& s) { return ! matchesSavedPlugin (s, saved->second); });
    });
    // Some plugins change their bytes on every read. They will be dirty on every editor close and saved at exit:
    // acceptable, but never keep reading until equal or put this comparison in save's three-write retry loop.
    if (changed)
        markDirty (false);
    if (captureForSave != nullptr)
        *captureForSave = std::move (captured);
    return changed;
}

bool MixDocument::checkPluginState (juce::AudioPluginInstance& plugin)
{
    if (pluginEditsDiscarded)
        return false;

    bool changed = false;
    const auto check = [&] (PluginChain* chain, const juce::Uuid& id)
    {
        if (chain == nullptr) return;
        for (int i = 0; i < chain->getNumSlots(); ++i)
            if (chain->getSlot (i).plugin.get() == &plugin)
            {
                bool complete = true;
                const auto live = chain->getState (i, &complete);
                const auto saved = savedPluginStates.find (id);
                changed = complete && (saved == savedPluginStates.end() || ! matchesSavedPlugin (live, saved->second));
            }
    };
    for (const auto& channel : session.channels) check (engine.getChannelChain (channel.id), channel.id);
    for (const auto& aux : session.auxes) check (engine.getAuxChain (aux.id), aux.id);
    for (const auto& fx : session.fx) check (engine.getFxChain (fx.id), fx.id);
    check (&engine.getMasterChain(), juce::Uuid::null());
    if (changed)
        markDirty (false);
    return changed;
}

void MixDocument::structureChanged()
{
    pluginEditsDiscarded = false;
    dirty = true;
    notifyStructure();
}

void MixDocument::valueChanged()
{
    pluginEditsDiscarded = false;
    dirty = true;
    notifyValue();
}

void MixDocument::notifyStructure()
{
    if (onStructureChanged)
        onStructureChanged();
}

void MixDocument::notifyValue()
{
    if (heldValueNotifications > 0)
    {
        valueNotificationHeld = true;   // a ValueBatch is open: it makes this one announcement when it closes
        return;
    }

    if (onValueChanged)
        onValueChanged();
}

} // namespace gocue::livemix
