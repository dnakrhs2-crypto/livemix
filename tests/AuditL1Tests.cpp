#include "ControlDispatcher.h"
#include "MixDocument.h"
#include "MuteGroups.h"
#include "PluginPreset.h"
#include "TestGainPlugin.h"
#include "ui/ChainDrawer.h"

#include <cmath>

namespace gocue::tests
{
namespace audit_l1
{
using namespace gocue::livemix;
using P = ControlProtocol;

// Explicit-instantiation access is confined to this test translation unit. Call
// the real drawer operation without changing production visibility or copying
// its preset replacement logic.
struct ApplyPreset
{
    using Type = void (ChainDrawer::*) (const PluginPreset&, bool);
    friend Type member (ApplyPreset);
};
template <typename Tag, typename Tag::Type method>
struct PrivateMethod
{
    friend typename Tag::Type member (Tag) { return method; }
};
template struct PrivateMethod<ApplyPreset, &ChainDrawer::applyPreset>;

struct MeterDisplay
{
    using Type = float (MeterBar::*)[2];
    friend Type member (MeterDisplay);
};
struct MeterHold
{
    using Type = float (MeterBar::*)[2];
    friend Type member (MeterHold);
};
template struct PrivateMethod<MeterDisplay, &MeterBar::display>;
template struct PrivateMethod<MeterHold, &MeterBar::hold>;

// Let the real PluginHost recreate the existing TestGainPlugin fixture.
class GainFormat final : public juce::AudioPluginFormat
{
public:
    juce::String getName() const override { return "Test"; }
    void findAllTypesForFile (juce::OwnedArray<juce::PluginDescription>&, const juce::String&) override {}
    bool fileMightContainThisPluginType (const juce::String& id) override { return id == "test://gain"; }
    juce::String getNameOfPluginFromIdentifier (const juce::String&) override { return "TestGain"; }
    bool pluginNeedsRescanning (const juce::PluginDescription&) override { return false; }
    bool doesPluginStillExist (const juce::PluginDescription&) override { return true; }
    bool canScanForPlugins() const override { return false; }
    bool isTrivialToScan() const override { return true; }
    juce::StringArray searchPathsForPlugins (const juce::FileSearchPath&, bool, bool) override { return {}; }
    juce::FileSearchPath getDefaultLocationsToSearch() override { return {}; }
    bool requiresUnblockedMessageThreadDuringCreation (const juce::PluginDescription&) const override { return false; }
private:
    void createPluginInstance (const juce::PluginDescription&, double, int, PluginCreationCallback callback) override
    {
        callback (std::make_unique<TestGainPlugin> (1.0f), {});
    }
};

// Same real engine/document/dispatcher setup and refresh callbacks as
// ControlDispatcherTests::Fixture; the renderer checks the settled audible output.
struct Fixture
{
    MixEngine engine;
    MixDocument document { engine };
    MuteGroups groups { document };
    juce::Uuid instance;
    ControlState state { ControlState::capture (document, groups, false) };
    ControlDispatcher dispatcher { document, groups, state, instance, [] { return false; } };
    PluginWindowManager windows;
    ChainDrawer drawer { document, windows };
    juce::int64 nextId = 1;

    Fixture()
    {
        engine.prepare (48000.0, 256);
        document.applyToEngine();
        document.onValueChanged = [this] { groups.apply(); };
        document.onStructureChanged = [this] { groups.apply(); };
        windows.onChainChanged = [this] (PluginChain&) { document.markDirty(); };
        engine.forEachChain ([this] (PluginChain& chain) { chain.setListener (&windows); });
        drawer.onChainEdited = [this] { groups.apply(); };
        engine.getPluginHost().getFormatManager().addFormat (std::make_unique<GainFormat>());
    }
    ~Fixture()
    {
        engine.forEachChain ([] (PluginChain& chain) { chain.setListener (nullptr); });
    }
    juce::Uuid channel() const { return document.getSession().channels[0].id; }
    ControlDispatcher::Result dispatch (P::CommandArgs args)
    {
        return dispatcher.dispatch ({ juce::String (nextId++), instance,
                                      document.getSessionGeneration(), {}, std::move (args) });
    }
    void apply (PluginChain& chain, const PluginPreset& preset)
    {
        drawer.setChain (&chain, "Audit");
        (drawer.*member (ApplyPreset {})) (preset, true);
    }
    float render (float amplitude, int blocks = 1)
    {
        juce::AudioBuffer<float> input (2, 256), output (2, 256);
        input.clear();
        juce::FloatVectorOperations::fill (input.getWritePointer (0), amplitude, 256);
        for (int b = 0; b < blocks; ++b)
            engine.renderBlock (input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        return output.getSample (0, 255);
    }
};
} // namespace audit_l1

class AuditL1Tests final : public juce::UnitTest
{
public:
    AuditL1Tests() : UnitTest ("Audit L1 live mix reproductions", "LiveMix") {}
    void runTest() override
    {
        testRestoreOffGroup();
    }
private:
    void testRestoreOffGroup()
    {
        using namespace audit_l1;
        beginTest ("audit L1-1: preset reload then explicit OFF");
        Fixture f;
        auto* chain = f.engine.getChannelChain (f.channel());
        expect (chain != nullptr);
        if (chain == nullptr) return;
        chain->addPlugin (std::make_unique<TestGainPlugin> (0.5f));
        expectWithinAbsoluteError (f.render (0.5f, 3), 0.25f, 1.0e-6f);

        PluginPreset saved, preset;
        saved.name = "Audit same-slot preset";
        bool complete = true;
        saved.plugins = chain->getStates (&complete);
        expect (complete);
        for (auto& slot : saved.plugins) slot.bypassed = false; // saveChainAsPreset policy
        expect (PluginPreset::fromJson (saved.toJson(), preset).wasOk());
        const auto slotId = chain->getSlot (0).state.slotId;
        expectEquals (f.document.addPluginGroup (f.channel()), 0);
        f.document.setPluginGroupMember (f.channel(), 0, slotId, true);
        f.document.setPluginGroupOff (f.channel(), 0, true);
        expectWithinAbsoluteError (f.render (0.5f, 3), 0.5f, 1.0e-6f);

        f.apply (*chain, preset);
        expectEquals (chain->getNumSlots(), 1);
        expect (chain->getSlot (0).plugin != nullptr && ! chain->getSlot (0).faulted.load());
        expect (chain->getSlot (0).state.slotId == slotId);
        expect (f.document.getSession().channels[0].pluginGroups[0].off);
        const auto restored = f.render (0.5f, 3);

        // One microphone: no other ON group can force the everywhere setter.
        const auto everywhereReply = f.dispatch (P::SetPluginGroupOffEverywhere { 1, true });
        const auto* everywhere = std::get_if<P::Ack> (&everywhereReply);
        expect (everywhere != nullptr);
        if (everywhere == nullptr) return;
        const auto* group = std::get_if<P::PluginGroupEverywhereResult> (&everywhere->result);
        expect (group != nullptr && group->off && group->count == 1);
        const auto afterEverywhere = f.render (0.5f, 3);
        const auto individualReply = f.dispatch (P::SetPluginGroupOff { f.channel(), 1, true });
        const auto* individual = std::get_if<P::Ack> (&individualReply);
        expect (individual != nullptr);
        if (individual == nullptr) return;
        const auto* individualGroup = std::get_if<P::PluginGroupResult> (&individual->result);
        expect (individualGroup != nullptr && individualGroup->off);
        const auto afterIndividual = f.render (0.5f, 3);
        const auto projection = ControlState::capture (f.document, f.groups, false);
        expect (projection.projection.channels[0].pluginGroups[0].off);
        logMessage ("L1-1 input=0.5, gain=0.5, OFF before reload=0.5; restored=" + juce::String (restored, 6)
            + ", after everywhere OFF=" + juce::String (afterEverywhere, 6)
            + ", after individual OFF=" + juce::String (afterIndividual, 6)
            + ", slot bypassed=" + juce::String ((int) chain->getSlot (0).bypassed.load())
            + ", model/control OFF=1, ACK changed=" + juce::String ((int) everywhere->changed)
            + "/" + juce::String ((int) individual->changed));
        // Healthy behavior is asserted: the reported defect must FAIL this test.
        expectWithinAbsoluteError (restored, 0.5f, 1.0e-6f, "An OFF group must stay audibly bypassed after replacement");
        expectWithinAbsoluteError (afterEverywhere, 0.5f, 1.0e-6f, "Explicit everywhere OFF must bypass the actual effect");
        expectWithinAbsoluteError (afterIndividual, 0.5f, 1.0e-6f, "Explicit microphone OFF must bypass the actual effect");
    }
};

static AuditL1Tests auditL1Tests;

class LiveMixRecallTests final : public juce::UnitTest
{
public:
    LiveMixRecallTests() : UnitTest ("LiveMix chain recall and mono meter", "LiveMix") {}

    void runTest() override
    {
        using namespace audit_l1;
        beginTest ("The mono mic meter displays and holds the louder post-insert side");
        struct RightOnly final : TestGainPlugin
        {
            RightOnly() : TestGainPlugin (1.0f) {}
            void processBlock (juce::AudioBuffer<float>& b, juce::MidiBuffer&) override
            {
                b.clear (0, 0, b.getNumSamples());
            }
        };
        Fixture f;
        f.engine.getChannelChain (f.channel())->addPlugin (std::make_unique<RightOnly>());
        f.render (0.25f, 4);
        const auto signal = f.engine.readChannelMeter (f.channel());
        expectEquals (signal.left, 0.0f);
        expectEquals (signal.right, 0.25f);
        MeterBar mono, stereo (true);
        mono.push (signal, false);
        stereo.push (signal, false);
        expectEquals ((mono.*member (MeterDisplay {}))[0], signal.right);
        expectEquals ((stereo.*member (MeterDisplay {}))[0], signal.left);
        expectEquals ((stereo.*member (MeterDisplay {}))[1], signal.right);
        mono.push (MixEngine::Meter {}, false);
        expectEquals ((mono.*member (MeterHold {}))[0], signal.right);
        mono.push ({ 0.5f, 0.125f }, false);
        expectEquals ((mono.*member (MeterDisplay {}))[0], 0.5f);

        // Opt in with an isolated directory of real bundles. No installed plugin scan.
        const auto root = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_RECALL_VST3_DIR", {});
        if (root.isEmpty()) return;
        const juce::File directory (root);
        for (const bool set : { false, true })
        {
            for (const bool folder : { false, true })
            {
                testRecall (directory, set, folder, { "G-LA2A" });
                testRecall (directory, set, folder, { "G-Denoise" });
            }
            testRecall (directory, set, false, { "G-Denoise", "G-Limiter" });
            testRecall (directory, set, true, { "G-Denoise", "G-ProQ4", "G-ProC3", "G-ProDS", "G-Limiter" });
            testRecall (directory, set, false, { "G-ProC3" });
            testRecall (directory, set, true, { "G-ProQ4" });
            testRecall (directory, set, true, { "G-ProQ4", "G-ProC3", "G-ProDS", "G-Limiter" });
        }
    }

private:
    void testRecall (const juce::File& root, bool set, bool folder, const juce::StringArray& names)
    {
        using namespace audit_l1;
        beginTest (names.joinIntoString (" + ") + (folder ? " (bundle)" : " (DLL)")
                   + (set ? " set" : " preset") + " preserves continuous audio with the same settings");
        Fixture f;
        auto& host = f.engine.getPluginHost();
        host.setBundledPluginsDirectory (root);
        auto& chain = *f.engine.getChannelChain (f.channel());
        for (const auto& product : names)
        {
            const auto bundle = root.getChildFile (product + ".vst3");
            const auto dll = bundle.getChildFile ("Contents/x86_64-win").getChildFile (bundle.getFileName());
            juce::OwnedArray<juce::PluginDescription> types;
            host.getKnownPlugins().scanAndAddFile ((folder ? bundle : dll).getFullPathName(), false, types, *host.getVST3Format());
            expectEquals (types.size(), 1);
            if (types.size() != 1) return;
            juce::String error;
            auto plugin = host.createInstance (*types[0], 48000, 256, error);
            expect (plugin != nullptr, error);
            if (! plugin) return;
            chain.addPlugin (std::move (plugin));
        }
        host.getKnownPlugins().scanFinished();
        const auto change = [&] (const juce::String& id, float value, int slot = 0) -> juce::AudioProcessorParameter*
        {
            const auto key = juce::String (juce::VST3ClientExtensions::convertJuceParameterId (id));
            for (auto* p : chain.getSlot (slot).plugin->getParameters())
                if (auto* param = dynamic_cast<juce::HostedAudioProcessorParameter*> (p))
                    if (param->getParameterID() == key)
                    {
                        p->setValueNotifyingHost (value);
                        return p;
                    }
            expect (false, "Missing " + id);
            return nullptr;
        };
        int editSlot = 0;
        juce::String editId = "gain";
        if (names[0] == "G-LA2A")
        {
            change ("peak_reduct", 76.0f / 102);
            change ("gain", 61.0f / 102);
            change ("comp_limit", 1.0f);
        }
        else if (names[0] == "G-Denoise")
        {
            editId = "reduction";
            change ("reduction", 0.0f);
        }
        else if (const int compressor = names.indexOf ("G-ProC3"); compressor >= 0)
        {
            editSlot = compressor;
            editId = "threshold";
            change ("style", 10.0f / 13, compressor);  // Vocal
            change ("threshold", 0.6f, compressor);    // -24 dB
            change ("auto_gain", 0.0f, compressor);
        }
        else
        {
            // Cut the test tone so a reset of the EQ alone is audible.
            editId = "band1_gain";
            change ("band1_on", 1.0f);
            change ("band1_freq", std::log (100.0f) / std::log (3000.0f));
            change ("band1_gain", 0.4f);
        }

        juce::AudioBuffer<float> in (2, 256), out (2, 256);
        in.clear();
        int position = 0;
        const auto render = [&]
        {
            for (int i = 0; i < 256; ++i)
                in.setSample (0, i, 0.125f * std::sin (juce::MathConstants<float>::twoPi * (position++ % 48) / 48.0f));
            f.engine.renderBlock (in.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, 256);
            return out.getMagnitude (0, 0, 256);
        };
        for (int i = 0; i < 200; ++i) render();
        const auto saved = chain.getStates();
        PluginPreset preset;
        PluginSet recalled;
        if (set)
        {
            const auto& session = f.document.getSession();
            const auto initial = capturePluginSet (1, "mic", "today", saved, &session.channels[0], session.fx, true, true);
            expect (PluginSet::fromJson (initial.toJson(), recalled).wasOk());
        }
        else
        {
            PluginPreset initial;
            initial.name = "mic";
            initial.plugins = saved;
            expect (PluginPreset::fromJson (initial.toJson(), preset).wasOk());
        }
        const auto recall = [&]
        {
            if (set) expect (f.document.applyPluginSet (chain, recalled).isEmpty());
            else f.apply (chain, preset);
        };
        for (int i = 0; i < 399; ++i) render();
        const float before = render();
        expect (before > 0.01f);
        recall();
        expectWithinAbsoluteError (render(), before, before * 0.02f, "First block peak after recall");

        // Don't capture state between changing a knob and recalling. The slot's
        // last read still describes the preset even though its live value differs.
        auto* knob = change (editId, 0.25f, editSlot);
        for (int i = 0; i < 200; ++i) render();
        expect (knob != nullptr && std::abs (knob->getValue() - 0.25f) < 0.01f);
        recall();
        render();
        expect (chain.getStates()[(size_t) editSlot].stateBase64 == saved[(size_t) editSlot].stateBase64, "Restore the saved knob setting");

        if (const int q4 = names.indexOf ("G-ProQ4"); q4 >= 0)
        {
            // A preset saved during Solo contains the active flag. Restoring it clears the audition.
            auto* solo = change ("band1_solo", 1.0f, q4);
            for (int i = 0; i < 200; ++i) render();
            expect (solo != nullptr && solo->getValue() == 1.0f);
            recalled.plugins = preset.plugins = chain.getStates();
            recall();
            render();
            expect (chain.getStates()[(size_t) q4].stateBase64 == saved[(size_t) q4].stateBase64, "Clear temporary Solo on recall");
        }
    }
};

static LiveMixRecallTests liveMixRecallTests;
} // namespace gocue::tests
