#include "LiveMixI18nShots.h"
#include "TestGainPlugin.h"
#include "livemix017/r5/RecorderChecks.h"
#include "../livemix/src/ui/MainComponent.h"
#include "ui/SettingsDialog.h"
#include "ControlState.h"

// MainWindow (including the native minimise handler) is defined in Main.cpp.
// Only construct its window. Do not run startup, open a user's session, start
// the control server or install anything. Supply the same temporary OBS roots
// as LiveMixPluginGroupWindowsTests through MainComponent's injection point.
namespace
{
gocue::livemix::ObsPluginActions temporaryObs (const gocue::livemix::LiveMixSettings& settings)
{
    using Installer = gocue::livemix::ObsPluginInstaller;
    return { [dir = settings.getSettingsDirectory()] { return Installer::Roots { dir, dir, dir, [] { return false; }, {} }; },
             [] (juce::String&) { return Installer::Result::failed; } };
}
}

#pragma push_macro("START_JUCE_APPLICATION")
#undef START_JUCE_APPLICATION
#define START_JUCE_APPLICATION(App)
#define MainComponent(doc, prefs) MainComponent (doc, prefs, temporaryObs (prefs))
#include "../livemix/src/Main.cpp"
#undef MainComponent
#pragma pop_macro("START_JUCE_APPLICATION")

namespace gocue::tests
{
namespace
{
using namespace livemix;
namespace rc = livemix::recording::checks;
using App = LiveMixApplication;
using Main = livemix::MainComponent;

// Private member access as in LiveMixPluginGroupWindowsTests. Attach the real
// window so hideToTray() works, and read the two labels the operator sees.
template<class Tag, typename Tag::Type value> struct Access { friend typename Tag::Type member (Tag) { return value; } };
struct Window { using Type = std::unique_ptr<App::MainWindow> App::*; friend Type member (Window); };
struct Status { using Type = juce::Label Main::*; friend Type member (Status); };
struct Hint { using Type = juce::Label Main::*; friend Type member (Hint); };
struct SavePreset { using Type = void (ChainDrawer::*)(); friend Type member (SavePreset); };
template struct Access<Window, &App::mainWindow>;
template struct Access<Status, &Main::statusLeft>;
template struct Access<Hint, &Main::statusRight>;
template struct Access<SavePreset, &ChainDrawer::saveChainAsPreset>;

// Four inputs from LiveMixI18nShotsTests, with the first input fed through
// JUCE's device callback as in Audit1212L1vTests. All other inputs are quiet.
class FakeDevice : public juce::AudioIODevice
{
public:
    explicit FakeDevice (const juce::String& type) : AudioIODevice ("I18n interface", type) {}
    ~FakeDevice() override { close(); }
    juce::StringArray getInputChannelNames() override { return { "1", "2", "3", "4" }; }
    juce::StringArray getOutputChannelNames() override { return { "1", "2", "3", "4", "5", "6" }; }
    juce::Array<double> getAvailableSampleRates() override { return { 44100, 48000, 96000 }; }
    juce::Array<int> getAvailableBufferSizes() override { return { 128, 256, 512 }; }
    int getDefaultBufferSize() override { return 256; }
    juce::String open (const juce::BigInteger& ins, const juce::BigInteger& outs, double sr, int bs) override
    { inputs = ins; outputs = outs; rate = sr; buffer = bs; opened = true; return {}; }
    void close() override { stop(); opened = false; }
    bool isOpen() override { return opened; }
    void start (juce::AudioIODeviceCallback* cb) override { callback = cb; if (cb != nullptr) cb->audioDeviceAboutToStart (this); }
    void stop() override { if (callback != nullptr) callback->audioDeviceStopped(); callback = nullptr; }
    bool isPlaying() override { return opened && callback != nullptr; }
    juce::String getLastError() override { return {}; }
    int getCurrentBufferSizeSamples() override { return buffer; }
    double getCurrentSampleRate() override { return rate; }
    int getCurrentBitDepth() override { return 24; }
    juce::BigInteger getActiveInputChannels() const override { return inputs; }
    juce::BigInteger getActiveOutputChannels() const override { return outputs; }
    int getInputLatencyInSamples() override { return 48; }
    int getOutputLatencyInSamples() override { return 96; }
    bool hasControlPanel() const override { return getTypeName() == "ASIO"; }
    bool showControlPanel() override { return false; }
    float render()
    {
        const int nIn = inputs.countNumberOfSetBits(), nOut = outputs.countNumberOfSetBits();
        juce::AudioBuffer<float> in (nIn, buffer), out (nOut, buffer);
        in.clear();
        std::fill_n (in.getWritePointer (0), buffer, 0.5f);
        for (int i = 0; i < 32; ++i)
            callback->audioDeviceIOCallbackWithContext (in.getArrayOfReadPointers(), nIn,
                                                        out.getArrayOfWritePointers(), nOut, buffer, {});
        return out.getMagnitude (0, 0, buffer);
    }
private:
    juce::BigInteger inputs, outputs;
    double rate = 48000;
    int buffer = 256;
    bool opened = false;
    juce::AudioIODeviceCallback* callback = nullptr;
};
class FakeType : public juce::AudioIODeviceType
{
public:
    explicit FakeType (const juce::String& type) : AudioIODeviceType (type) {}
    void scanForDevices() override {}
    juce::StringArray getDeviceNames (bool) const override { return { "I18n interface" }; }
    int getDefaultDeviceIndex (bool) const override { return 0; }
    bool hasSeparateInputsAndOutputs() const override { return getTypeName() != "ASIO"; }
    int getIndexOfDevice (juce::AudioIODevice*, bool) const override { return 0; }
    juce::AudioIODevice* createDevice (const juce::String&, const juce::String&) override { return new FakeDevice (getTypeName()); }
};

template <typename T>
T& control (juce::Component& root, const juce::String& text = {})
{
    auto* found = i18nshots::findComponent (root, [&] (auto& c)
    {
        if (! dynamic_cast<T*> (&c) || ! c.isShowing()) return false;
        auto* b = dynamic_cast<juce::Button*> (&c);
        return text.isEmpty() || (b && b->getButtonText() == text);
    });
    if (! found) throw std::runtime_error ("Missing control " + text.toStdString());
    return *dynamic_cast<T*> (found);
}

void click (juce::Button& button)
{
    if (! button.isEnabled()) throw std::runtime_error ("Disabled button " + button.getButtonText().toStdString());
    button.triggerClick();
    i18nshots::dispatch();   // includes the drawer's deferred bypass change
}

juce::Button& byTip (juce::Component& root, const juce::String& tip)
{
    auto* found = i18nshots::findComponent (root, [&] (auto& c)
    {
        auto* b = dynamic_cast<juce::Button*> (&c);
        return b && b->isShowing() && b->getTooltip() == tip;
    });
    if (! found) throw std::runtime_error ("Missing button " + tip.toStdString());
    return *dynamic_cast<juce::Button*> (found);
}

template<class T>
T& visibleWindow()
{
    auto& desktop = juce::Desktop::getInstance();
    for (int i = 0; i < desktop.getNumComponents(); ++i)
        if (auto* w = dynamic_cast<T*> (desktop.getComponent (i)); w && w->isVisible())
            return *w;
    throw std::runtime_error ("Expected an open window");
}

juce::MouseEvent press (juce::Component& target, int clicks = 1)
{
    const auto now = juce::Time::getCurrentTime();
    const auto at = target.getLocalBounds().getCentre().toFloat();
    return { juce::Desktop::getInstance().getMainMouseSource(), at, juce::ModifierKeys::leftButtonModifier,
             1.0f, 0, 0, 0, 0, &target, &target, now, at, now, clicks, false };
}

void confirmDelete()
{
    auto* alert = dynamic_cast<juce::AlertWindow*> (juce::Component::getCurrentlyModalComponent());
    if (! alert) throw std::runtime_error ("No deletion prompt");
    click (control<juce::Button> (*alert, tr ("삭제")));
}

struct Mixer
{
    rc::Temp temp;
    LiveMixSettings settings { temp.path.getChildFile ("settings") };
    MixEngine engine { "Local\\LiveMix.AuditL56v." + juce::Uuid().toString() };
    MixDocument doc;
    App app;

    explicit Mixer (rc::Result& r) : doc (startDevice (r))
    {
        app.*member (Window {}) = std::make_unique<App::MainWindow> (app, doc, settings);
        window().setSize (1440, 900);
        doc.applyToEngine();
        i18nshots::dispatch();
    }

    ~Mixer()
    {
        SettingsDialog::closeIfOpen();
        app.*member (Window {}) = nullptr;
        i18nshots::dispatch();
    }

    MixEngine& startDevice (rc::Result& r)
    {
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        settings.setMicMuteHotkey ({});
        settings.setFxMuteHotkey ({});
        settings.setWindowHotkey ({});
        settings.setMicAllMuteHotkey ({});
        settings.setFxAllMuteHotkey ({});
        engine.getDeviceManager().addAudioDeviceType (std::make_unique<FakeType> ("ASIO"));
        const auto error = engine.initialise (nullptr);
        r.require (error.isEmpty() && engine.isDeviceRunning() && engine.getNumDeviceInputs() >= 3
                   && engine.getNumDeviceOutputs() >= 2, "Open multichannel interface " + error.toStdString());
        return engine;
    }

    App::MainWindow& window() { return *(app.*member (Window {})); }
    Main& main() { return window().getMainComponent(); }
    const MixChannel& mic (size_t i = 0) { return doc.getSession().channels.at (i); }
    float render() { return dynamic_cast<FakeDevice&> (*engine.getDeviceManager().getCurrentAudioDevice()).render(); }

    ChannelCard& card (size_t i = 0)
    {
        auto* found = i18nshots::findComponent (main(), [&] (auto& c)
        {
            auto* ch = dynamic_cast<ChannelCard*> (&c);
            return ch && ch->isShowing() && ch->getChannelId() == mic (i).id;
        });
        if (! found) throw std::runtime_error ("No visible microphone card");
        return *dynamic_cast<ChannelCard*> (found);
    }

    PluginChain& chain (size_t i = 0)
    {
        auto* c = engine.getChannelChain (mic (i).id);
        if (! c) throw std::runtime_error ("Missing microphone chain");
        return *c;
    }

    void addGain (size_t i = 0)
    {
        chain (i).addPlugin (std::make_unique<TestGainPlugin> (0.5f));
        doc.markDirty();
    }

    void addMic() { click (control<juce::Button> (main(), tr ("+ 마이크 채널 추가"))); }

    ChainDrawer& openChain()
    {
        click (control<juce::Button> (card(), tr ("체인 열기")));
        return control<ChainDrawer> (main());
    }

    juce::DialogWindow& openSettings()
    {
        main().menuItemSelected (1, 2);
        i18nshots::dispatch();
        auto* dialog = i18nshots::dialogNamed (tr ("설정"));
        if (! dialog) throw std::runtime_error ("Open settings");
        return *dialog;
    }
};

void allMicsOn (rc::Result& r)
{
    Mixer m (r);
    m.addMic();
    for (size_t i : { 0, 1 })
    {
        m.addGain (i);
        r.require (m.doc.addPluginGroup (m.mic (i).id) == 0, "Group 1 on each microphone");
        m.doc.setPluginGroupMember (m.mic (i).id, 0, m.chain (i).getSlot (0).state.slotId, true);
    }
    const auto bypass = [&] (size_t i) { return m.chain (i).getSlot (0).bypassed.load(); };
    const auto off = [&] (size_t i) { return m.mic (i).pluginGroups.at (0).off; };
    r.require (std::abs (m.render() - 0.25f) < 1e-6f, "Only mic 1 has signal, through its half-gain effect");

    auto& drawer = m.openChain();
    click (control<juce::ToggleButton> (drawer));
    click (control<juce::Button> (drawer, juce::String::fromUTF8 ("✕")));
    click (control<juce::TextButton> (m.card (1), "1"));
    const float before = m.render();
    r.require (! drawer.isVisible() && ! off (0) && off (1) && bypass (0) && bypass (1)
               && std::abs (before - 0.5f) < 1e-6f, "Mic 1 manually bypassed with group ON, mic 2 group OFF");

    // Companion's plugin-group-all, mode on. Validate the wire command and
    // dispatch it against this session, as in ControlProtocol/DispatcherTests.
    using P = ControlProtocol;
    const juce::Uuid instance;
    auto& groups = m.main().getMuteGroups();
    const auto running = [&] { return m.engine.isDeviceRunning(); };
    ControlState state { ControlState::capture (m.doc, groups, running()) };
    ControlDispatcher dispatcher (m.doc, groups, state, instance, running);
    auto request = juce::JSON::parse (R"({"v":1,"type":"command","id":"2","command":"setPluginGroupOffEverywhere","args":{"index":1,"off":false}})");
    request.getDynamicObject()->setProperty ("instanceId", instance.toString());
    request.getDynamicObject()->setProperty ("sessionId", m.doc.getSessionGeneration().toString());
    const auto validated = P::validate (request);
    const auto& command = std::get<P::Command> (std::get<P::ClientMessage> (validated));
    const auto reply = dispatcher.dispatch (command);
    const auto& ack = std::get<P::Ack> (reply);
    r.require (ack.changed && std::get<P::PluginGroupEverywhereResult> (ack.result).count == 2
               && ! off (0) && ! off (1) && ! bypass (1), "Both groups ON and mic 2 effect enabled");
    const float after = m.render();
    const auto file = m.temp.path.getChildFile ("groups.livemix");
    MixSession saved;
    r.require (m.doc.save (file).wasOk() && MixSession::load (file, saved).wasOk(), "Read the saved chain");
    const bool stored = saved.channels.at (0).chain.at (0).bypassed;
    juce::String observed;
    observed << "Both groups ON, mic 1 peak " << before << " -> " << after
             << ", manual bypass live " << (int) bypass (0) << ", saved " << (int) stored;
    r.require (bypass (0) && stored && std::abs (after - before) < 1e-6f, observed.toStdString());
}

// The left count is painted, not a Label. Take references from the same
// on-screen row when the group is empty and when it has one live member.
struct GroupLists
{
    juce::ListBox *left = nullptr, *right = nullptr;

    explicit GroupLists (PluginGroupsWindow& window)
    {
        for (auto* c : window.getContentComponent()->getChildren())
            if (auto* list = dynamic_cast<juce::ListBox*> (c))
                (left ? right : left) = list;
        if (! left || ! right) throw std::runtime_error ("Missing group or member list");
        if (left->getX() > right->getX()) std::swap (left, right);
    }

    juce::MemoryBlock row() const { return paintedRow (*left); }
    juce::MemoryBlock memberRow() const { return paintedRow (*right); }

    static juce::MemoryBlock paintedRow (juce::ListBox& list)
    {
        auto* model = list.getListBoxModel();
        if (model->getNumRows() != 1) throw std::runtime_error ("Expected one row");
        juce::Image image (juce::Image::ARGB, list.getWidth(), list.getRowHeight(), true);
        {
            juce::Graphics g (image);
            model->paintListBoxItem (0, g, image.getWidth(), image.getHeight(), true);
        }
        const juce::Image::BitmapData pixels (image, juce::Image::BitmapData::readOnly);
        return { pixels.data, (size_t) (pixels.height * pixels.lineStride) };
    }
};

void repeatedGroupOff (rc::Result& r)
{
    Mixer m (r);
    auto& host = m.engine.getPluginHost();
    juce::OwnedArray<juce::PluginDescription> types;
    const auto plugin = juce::File (LM_VST3_SHELL).getSiblingFile ("LiveMix Test Params.vst3");
    host.getVST3Format()->findAllTypesForFile (types, plugin.getFullPathName());
    r.require (types.size() == 1, "Load the half-gain fixture for a real session round trip");
    juce::String error;
    auto instance = host.createInstance (*types[0], m.engine.getSampleRate(), m.engine.getBlockSize(), error);
    r.require (instance != nullptr, error.toStdString());
    m.chain().addPlugin (std::move (instance));
    const auto id = m.mic().id;
    m.doc.addPluginGroup (id);
    m.doc.setPluginGroupMember (id, 0, m.chain().getSlot (0).state.slotId, true);
    auto& drawer = m.openChain();
    click (control<juce::Button> (m.card(), tr ("플러그인 그룹")));
    const GroupLists lists (visibleWindow<PluginGroupsWindow>());
    const auto on = lists.memberRow();
    const auto chipOff = [&] { return control<ChainChip> (m.card()).off; };
    const auto powerOn = [&] { return control<juce::ToggleButton> (drawer).getToggleState(); };
    r.require (! chipOff() && powerOn() && std::abs (m.render() - 0.25f) < 1e-6f, "Effect on in both views and audio");
    click (control<juce::TextButton> (m.card(), "1"));
    const auto off = lists.memberRow();
    auto& power = control<juce::ToggleButton> (drawer);
    if (power.isEnabled()) click (power);
    r.require (on != off && lists.memberRow() == off && chipOff() && ! powerOn()
               && std::abs (m.render() - 0.5f) < 1e-6f, "Group OFF holds the individual switch and shows the bypassed member");
    const auto file = m.temp.path.getChildFile ("off.livemix");
    r.require (m.doc.save (file).wasOk(), "Save group OFF");

    using P = ControlProtocol;
    const juce::Uuid instanceId;
    auto& groups = m.main().getMuteGroups();
    ControlState state { ControlState::capture (m.doc, groups, true) };
    ControlDispatcher dispatcher (m.doc, groups, state, instanceId, [] { return true; });
    const auto repeat = [&] (const P::CommandArgs& args, bool changesSavedBypass)
    {
        const auto revision = state.getCurrent().revision;
        const auto reply = dispatcher.dispatch ({ "1", instanceId, m.doc.getSessionGeneration(), {}, args });
        const auto& ack = std::get<P::Ack> (reply);
        i18nshots::dispatch();
        r.require (! ack.changed && ack.context.revision == revision + (changesSavedBypass ? 1 : 0),
                   "Group unchanged, only a new dirty flag advances the revision");
        r.require (chipOff() && ! powerOn() && lists.memberRow() == off && std::abs (m.render() - 0.5f) < 1e-6f,
                   "Card, drawer, open member list and dry output agree after OFF");
    };
    repeat (P::SetPluginGroupOff { id, 1, true }, false);
    r.require (! m.doc.isDirty(), "Already correct OFF stays clean");

    // Reproduce the old drawer's direct switch write, both without and with a subsequent save.
    m.chain().setBypassed (0, false);
    i18nshots::dispatch();
    r.require (! chipOff() && powerOn() && lists.memberRow() == on && std::abs (m.render() - 0.25f) < 1e-6f,
               "Old individual ON left all three views active");
    m.doc.discardUnsavedChanges();
    repeat (P::SetPluginGroupOffEverywhere { 1, true }, false);
    r.require (! m.doc.isDirty(), "Returning to the stored bypass is a runtime-only repair");
    m.chain().setBypassed (0, false);
    r.require (m.main().saveSession() && ! m.doc.isDirty(), "Old session saved with an active member");
    const auto old = file.getSiblingFile ("legacy.livemix");
    r.require (file.copyFileTo (old), "Keep a copy for testing old sessions");
    repeat (P::SetPluginGroupOff { id, 1, true }, true);
    r.require (m.doc.isDirty() && m.doc.checkPluginStates(), "Bypass differs from the stored state even when parameters match");
    m.main().newSession();
    i18nshots::dispatch();
    MixSession saved;
    r.require (MixSession::load (file, saved).wasOk() && saved.channels.at (0).chain.at (0).bypassed,
               "Leaving the session saved the repaired switch");
    for (const auto& session : { file, old })
    {
        m.main().openSession (session);
        i18nshots::dispatch();
        r.require (m.doc.getFile() == session && m.chain().getSlot (0).plugin && m.chain().getSlot (0).bypassed.load()
                   && chipOff() && std::abs (m.render() - 0.5f) < 1e-6f, "Both current and legacy files reopen bypassed");
    }
}

void deletedMember (rc::Result& r)
{
    Mixer m (r);
    m.addGain();
    const auto openGroups = [&] () -> PluginGroupsWindow&
    {
        click (control<juce::Button> (m.card(), tr ("플러그인 그룹")));
        return visibleWindow<PluginGroupsWindow>();
    };
    const auto tip = [&] { return control<juce::TextButton> (m.card(), "1").getTooltip(); };
    auto& window = openGroups();
    click (control<juce::Button> (window, tr ("+ 그룹 추가")));
    const GroupLists lists (window);
    const auto empty = lists.row();
    const auto emptyTip = tip();
    auto* members = lists.right->getListBoxModel();
    r.require (members->getNumRows() == 1, "One plug-in available on the right");
    members->listBoxItemClicked (0, press (*lists.right));
    i18nshots::dispatch();
    const auto one = lists.row();
    r.require (m.mic().pluginGroups.at (0).slots.size() == 1 && empty != one && emptyTip != tip(),
               "Joining the group changes both visible counts");
    window.closeButtonPressed();

    auto& drawer = m.openChain();
    click (byTip (drawer, tr ("체인에서 빼기")));
    confirmDelete();
    r.require (m.chain().getNumSlots() == 0, "Delete the only effect");
    click (control<juce::Button> (drawer, juce::String::fromUTF8 ("✕")));
    const GroupLists reopened (openGroups());
    const auto shown = reopened.row();
    const int rows = reopened.right->getListBoxModel()->getNumRows();
    const auto cardTip = tip();
    m.main().hotkeyPressed (Main::firstPluginGroupWindowHotkeyId);
    i18nshots::dispatch();
    const auto status = (m.main().*member (Status {})).getText();
    juce::String observed;
    observed << "Group 1 left count " << (shown == one ? "1" : shown == empty ? "0" : "unknown")
             << ", right rows " << rows << ", tooltip '" << cardTip << "', hotkey '" << status << "'";
    r.require (shown == empty && rows == 0 && cardTip == emptyTip
               && status == trf ("플러그인 그룹 {0}에 넣은 플러그인이 없습니다", juce::String (1)), observed.toStdString());
}

void renamedOwner (rc::Result& r)
{
    Mixer m (r);
    const auto oldName = juce::String::fromUTF8 ("진행"), newName = juce::String::fromUTF8 ("게스트");
    m.doc.renameChannel (m.mic().id, oldName);
    m.addGain();
    auto& drawer = m.openChain();
    auto& name = control<NameLabel> (m.card());
    auto& title = control<juce::Label> (drawer);
    r.require (name.getText() == oldName && title.getText() == trf ("{0} · VST3 체인", oldName)
               && name.isShowing() && drawer.isShowing() && ! name.getScreenBounds().intersects (drawer.getScreenBounds()),
               "Name and chain shown side by side");

    static_cast<juce::Component&> (name).mouseDoubleClick (press (name, 2));
    auto* edit = name.getCurrentTextEditor();
    r.require (edit != nullptr, "Double-click opens the microphone name");
    edit->setText (newName);
    edit->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));
    i18nshots::dispatch();
    r.require (m.mic().name == newName && name.getText() == newName && ! name.isBeingEdited()
               && drawer.getChain() == &m.chain(), "Commit new name without closing the chain");
    click (control<juce::Button> (drawer, tr ("열기")));
    auto& editor = visibleWindow<PluginEditorWindow>();
    r.require (&editor.getPlugin() == m.chain().getSlot (0).plugin.get(), "Open the effect in that chain");
    const auto editorTitle = editor.getName();
    const auto effect = editor.getPlugin().getName();
    editor.closeButtonPressed();
    i18nshots::dispatch();

    // The menu enumerates Documents/LiveMix. Enter at its save-item callback
    // (ChainDrawer.cpp, result 2) and cancel before any preset file access.
    (drawer.*member (SavePreset {}))();
    auto* prompt = dynamic_cast<juce::AlertWindow*> (juce::Component::getCurrentlyModalComponent());
    r.require (prompt != nullptr, "Preset name prompt");
    const auto preset = prompt->getTextEditorContents ("name");
    prompt->exitModalState (0);
    i18nshots::dispatch();
    juce::String observed;
    observed << "Card '" << name.getText() << "', drawer '" << title.getText()
             << "', editor '" << editorTitle << "', preset '" << preset << "'";
    r.require (title.getText() == trf ("{0} · VST3 체인", newName)
               && editorTitle == newName + " - " + effect && preset == newName, observed.toStdString());

    m.engine.getPluginHost().getKnownPlugins().addType (m.chain().getSlot (0).plugin->getPluginDescription());
    drawer.showPluginSearch();
    auto* picker = i18nshots::dialogNamed (tr ("플러그인 검색"));
    r.require (picker != nullptr, "Open plugin search");
    click (control<juce::Button> (drawer, tr ("열기")));
    m.doc.renameChannel (m.mic().id, oldName);
    i18nshots::dispatch();
    r.require (i18nshots::dialogNamed (tr ("플러그인 검색")) == picker
               && control<juce::Label> (*picker->getContentComponent()).getText() == trf ("{0} · VST3 체인", oldName)
               && visibleWindow<PluginEditorWindow>().getName() == oldName + " - " + effect,
               "Renaming keeps the open search and editor on the same chain and updates both titles");
}

void renamedCardEditor (rc::Result& r)
{
    Mixer m (r);
    const auto oldName = juce::String::fromUTF8 ("진행"), newName = juce::String::fromUTF8 ("게스트");
    m.doc.renameChannel (m.mic().id, oldName);
    m.addGain();
    i18nshots::dispatch();
    r.require (m.card().onOpenPluginEditor != nullptr, "The card opens its effects");
    m.card().onOpenPluginEditor (m.mic().id, 0);   // the effect chip on the card, the chain drawer closed
    i18nshots::dispatch();
    auto& editor = visibleWindow<PluginEditorWindow>();
    const auto effect = editor.getPlugin().getName();
    r.require (editor.getName() == oldName + " - " + effect, "Editor opened from the card");
    m.doc.renameChannel (m.mic().id, newName);
    i18nshots::dispatch();
    r.require (visibleWindow<PluginEditorWindow>().getName() == newName + " - " + effect,
               ("Editor title after the rename: '" + visibleWindow<PluginEditorWindow>().getName() + "'").toStdString());
    editor.closeButtonPressed();
    i18nshots::dispatch();
}

// An aux rename is a structure change and an FX rename a value change: their open editors follow as well. An FX
// editor opened from its chain drawer carries the FX name; one opened from the FX drawer's chip keeps "FX - ".
void renamedAuxFxEditors (rc::Result& r)
{
    Mixer m (r);
    const auto editorFor = [] (const juce::AudioPluginInstance& plugin) -> PluginEditorWindow&
    {
        auto& desktop = juce::Desktop::getInstance();
        for (int i = 0; i < desktop.getNumComponents(); ++i)
            if (auto* w = dynamic_cast<PluginEditorWindow*> (desktop.getComponent (i)); w && w->isVisible() && &w->getPlugin() == &plugin)
                return *w;
        throw std::runtime_error ("Expected the effect's editor");
    };

    const auto aux = m.doc.addAux();
    r.require (! aux.isNull(), "An aux");
    auto* auxChain = m.engine.getAuxChain (aux);
    r.require (auxChain != nullptr, "Aux chain");
    auxChain->addPlugin (std::make_unique<TestGainPlugin> (0.5f));
    m.doc.markDirty();
    i18nshots::dispatch();
    auto* auxCard = dynamic_cast<AuxCard*> (i18nshots::findComponent (m.main(), [&] (auto& c)
    {
        auto* a = dynamic_cast<AuxCard*> (&c);
        return a && a->getAuxId() == aux;
    }));
    r.require (auxCard != nullptr && auxCard->onOpenPluginEditor != nullptr, "The aux card opens its effects");
    auxCard->onOpenPluginEditor (aux, 0);   // the effect chip on the aux card, the chain drawer closed
    i18nshots::dispatch();
    auto& auxEffect = *auxChain->getSlot (0).plugin;
    const auto effect = auxEffect.getName();
    const auto oldAux = m.doc.getSession().findAux (aux)->name;
    r.require (editorFor (auxEffect).getName() == oldAux + " - " + effect, "Aux editor opened from the card");
    const auto monitor = juce::String::fromUTF8 ("모니터");
    m.doc.renameAux (aux, monitor);
    i18nshots::dispatch();
    r.require (editorFor (auxEffect).getName() == monitor + " - " + effect,
               ("Aux editor title after the rename: '" + editorFor (auxEffect).getName() + "'").toStdString());
    editorFor (auxEffect).closeButtonPressed();
    i18nshots::dispatch();

    const auto fx = m.doc.getSession().fx.at (0).id;
    auto* fxChain = m.engine.getFxChain (fx);
    r.require (fxChain != nullptr, "FX chain");
    fxChain->addPlugin (std::make_unique<TestGainPlugin> (0.5f));
    fxChain->addPlugin (std::make_unique<TestGainPlugin> (0.25f));
    m.doc.markDirty();
    i18nshots::dispatch();
    click (control<juce::Button> (control<TopBar> (m.main()), trf ("FX 채널{0}", juce::String ("  1"))));
    auto& fxDrawer = control<FxDrawer> (m.main());
    r.require (fxDrawer.onOpenChain != nullptr && fxDrawer.onOpenPluginEditor != nullptr, "The FX drawer opens its chain and effects");
    fxDrawer.onOpenChain (fx);
    i18nshots::dispatch();
    auto& chainDrawer = control<ChainDrawer> (m.main());
    chainDrawer.openEditor (0);                // 체인 열기 -> 열기
    fxDrawer.onOpenPluginEditor (fx, 1);       // the chip in the FX drawer
    i18nshots::dispatch();
    auto& fromChain = *fxChain->getSlot (0).plugin;
    auto& fromChip = *fxChain->getSlot (1).plugin;
    const auto oldFx = m.doc.getSession().findFx (fx)->name;
    r.require (editorFor (fromChain).getName() == "FX " + oldFx + " - " + effect && editorFor (fromChip).getName() == "FX - " + effect,
               "FX editors opened from the chain drawer and from the chip");
    chainDrawer.onClose();
    i18nshots::dispatch();
    const auto vocal = juce::String::fromUTF8 ("보컬 리버브");
    m.doc.renameFx (fx, vocal);
    i18nshots::dispatch();
    r.require (editorFor (fromChain).getName() == "FX " + vocal + " - " + effect,
               ("FX editor title after the rename, its chain drawer closed: '" + editorFor (fromChain).getName() + "'").toStdString());
    r.require (editorFor (fromChip).getName() == "FX - " + effect,
               ("The chip's FX editor keeps its title: '" + editorFor (fromChip).getName() + "'").toStdString());
    editorFor (fromChain).closeButtonPressed();
    editorFor (fromChip).closeButtonPressed();
    i18nshots::dispatch();
}

juce::String micHotkeyLabel (juce::DialogWindow& settings, int number)
{
    const auto id = "hotkey-mic-" + juce::String (number);
    auto* key = i18nshots::findComponent (settings, [&] (auto& c) { return c.getComponentID() == id; });
    if (key && key->isShowing())
        for (auto* c : key->getParentComponent()->getChildren())
            if (auto* label = dynamic_cast<juce::Label*> (c); label && label->isShowing()
                && label->getY() == key->getY() && label->getRight() == key->getX())
                return label->getText();
    throw std::runtime_error ("Missing hotkey row " + id.toStdString());
}

void newMicNames (rc::Result& r)
{
    Mixer m (r);
    m.addMic();
    const auto second = m.mic (1);
    // On gom's desktop (the release gate) this process is not the foreground one, and a JUCE menu then closes itself at
    // the first event or timer tick it hears more than 10 ms after it opened: the menu is opened by the button's own
    // callback, not a posted click, and answered before any message is dispatched.
    auto& menuButton = byTip (m.card(), tr ("채널 메뉴"));
    r.require (menuButton.isEnabled() && menuButton.onClick != nullptr, "Channel menu button");
    i18nshots::dispatch();
    menuButton.onClick();
    auto* menu = juce::Component::getCurrentlyModalComponent();
    r.require (menu != nullptr, "Channel menu");
    menu->exitModalState (3);   // ChannelCard::showMenu, 이 채널 삭제
    i18nshots::dispatch();
    confirmDelete();
    r.require (m.doc.getSession().channels.size() == 1 && m.mic().id == second.id, "Deleted mic 1");
    m.addMic();
    r.require (m.doc.getSession().channels.size() == 2 && m.mic().id != m.mic (1).id
               && m.mic().inputFirst != m.mic (1).inputFirst && m.mic (1).inputFirst < m.engine.getNumDeviceInputs(),
               "Two different live inputs");
    const auto firstName = control<NameLabel> (m.card()).getText();
    const auto nextName = control<NameLabel> (m.card (1)).getText();
    auto& settings = m.openSettings();
    const auto firstKey = micHotkeyLabel (settings, 1), nextKey = micHotkeyLabel (settings, 2);
    juce::String observed;
    observed << "Inputs " << m.mic().inputFirst + 1 << "/" << m.mic (1).inputFirst + 1
             << ", cards '" << firstName << "' / '" << nextName << "', keys '" << firstKey << "' / '" << nextKey << "'";
    r.require (firstName == second.name && firstName != nextName && firstKey != nextKey, observed.toStdString());
    m.doc.renameChannel (m.mic (1).id, firstName);
    i18nshots::dispatch();
    r.require (m.mic (1).name == firstName && micHotkeyLabel (settings, 1) != micHotkeyLabel (settings, 2),
               "Duplicate user names stay intact and the hotkey rows identify their different targets");
    const auto reverb = m.doc.getSession().fx.at (0).id;
    m.doc.addFx();
    m.doc.removeFx (reverb);
    m.doc.addFx();
    const auto& fx = m.doc.getSession().fx;
    r.require (fx.at (0).name == "FX 2" && fx.at (1).name != fx.at (0).name, "Replacing reverb keeps the existing FX 2 unique");
}

// Sample the painted bar above the dB scale. Compare with the same silent
// tab before playback, including the white peak marker (Widgets.h, MeterBar).
struct Bar
{
    int lit = 0, peakX = -1;
};

Bar readBar (FxDrawer& drawer, const juce::Image& quiet)
{
    auto& meter = control<MeterBar> (drawer);
    auto image = meter.createComponentSnapshot (meter.getLocalBounds());
    if (image.getBounds() != quiet.getBounds() || image.getHeight() < 10)
        throw std::runtime_error ("Missing or resized FX meter");
    Bar bar;
    for (int x = 0; x < image.getWidth(); ++x)
    {
        auto pixel = image.getPixelAt (x, 5);
        if (pixel != quiet.getPixelAt (x, 5)) ++bar.lit;
        if (juce::jmin (pixel.getRed(), pixel.getGreen(), pixel.getBlue()) > 215) bar.peakX = x;
    }
    return bar;
}

void fxTabMeter (rc::Result& r)
{
    Mixer m (r);
    click (control<juce::Button> (control<TopBar> (m.main()), trf ("FX 채널{0}", juce::String ("  1"))));
    auto& drawer = control<FxDrawer> (m.main());
    click (control<juce::Button> (drawer, tr ("+ FX 채널")));
    const auto& fx = m.doc.getSession().fx;
    m.doc.setSend (m.mic().id, fx.at (0).id, 1.0, false);
    r.require (m.mic().sends.at (1).amount == 0.0 && control<juce::Button> (drawer, "FX2").getToggleState(),
               "Silent FX 2 selected");
    auto& meter = control<MeterBar> (drawer);
    const auto quiet = meter.createComponentSnapshot (meter.getLocalBounds());
    click (control<juce::Button> (drawer, "FX1  " + fx.at (0).name));

    // Let MainComponent's 30 Hz timer read and display FX 1. Keep rendering
    // the same microphone across the tab change, with no send at all to FX 2.
    r.require (rc::waitFor ([&]
    {
        m.render();
        i18nshots::dispatch();
        return readBar (drawer, quiet).peakX > quiet.getWidth() / 2;
    }, 3000), "FX 1 peak visible");
    const auto before = readBar (drawer, quiet);
    click (control<juce::Button> (drawer, "FX2"));
    r.require (control<juce::Button> (drawer, "FX2").getToggleState(), "FX 2 tab active");
    const auto switched = readBar (drawer, quiet);
    const auto start = juce::Time::getMillisecondCounterHiRes();
    double heldMs = 0.0;
    const bool released = rc::waitFor ([&]
    {
        m.render();
        i18nshots::dispatch();
        heldMs = juce::Time::getMillisecondCounterHiRes() - start;
        return readBar (drawer, quiet).peakX < before.peakX;
    }, 3000);
    m.render();
    const auto first = m.engine.readFxMeter (fx.at (0).id);
    const auto second = m.engine.readFxMeter (fx.at (1).id);
    r.require (first.left > 0.1f && second.left == 0 && second.right == 0, "Only FX 1 carries audio");
    juce::String observed;
    observed << "Engine FX1/FX2 " << first.left << "/" << second.left
             << ", FX1 peak x " << before.peakX << ", FX2 lit pixels " << switched.lit
             << ", peak x " << switched.peakX << ", held " << (released ? "" : "at least ")
             << juce::String (heldMs / 1000.0, 2) << " s";
    r.require (switched.lit == 0 && switched.peakX < 0, observed.toStdString());
}

void minimiseHint (rc::Result& r)
{
    Mixer m (r);
    auto& hint = m.main().*member (Hint {});
    r.require (m.main().getWidth() >= 700 && hint.isShowing() && m.settings.getMinimiseToTray(),
               "Wide main window, minimise to tray enabled");
    auto& settings = m.openSettings();
    m.main().setSize (680, 860);
    r.require (m.settings.getCloseAsk() && hint.getText().isEmpty(), "Narrow hint is hidden while closing asks first");
    auto& ask = control<juce::ToggleButton> (settings, tr ("닫을 때 물어보기 (종료할지 트레이로 갈지)"));
    click (ask);
    r.require (hint.getText() == tr ("최소화·X → 트레이"), "Narrow hint when both actions go to tray");
    click (ask);
    m.main().setSize (1400, 860);
    click (control<juce::ToggleButton> (settings, tr ("최소화하면 트레이로 (창은 사라지고 소리는 계속)")));
    settings.closeButtonPressed();
    i18nshots::dispatch();
    r.require (! m.settings.getMinimiseToTray() && ! i18nshots::dialogNamed (tr ("설정")), "Close with tray option OFF");
    const auto text = hint.getText();
    const auto hwnd = static_cast<HWND> (m.window().getWindowHandle());
    SendMessageW (hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    i18nshots::dispatch();
    const bool minimised = IsIconic (hwnd) != FALSE;
    const bool visible = IsWindowVisible (hwnd) != FALSE;
    juce::String observed;
    observed << "Tray OFF, hint '" << text << "', native minimised " << (int) minimised
             << ", visible " << (int) visible;
    r.require (minimised && visible && text != tr ("최소화하면 트레이에서 계속 동작합니다"), observed.toStdString());
}

class Audit1212L56vTests final : public juce::UnitTest
{
public:
    Audit1212L56vTests() : UnitTest ("Audit1212 L56v", "LiveMix") {}

    void runTest() override
    {
        const auto report = [this] (const rc::Result& result)
        {
            beginTest (juce::String (result.name));
            for (const auto& assertion : result.assertions)
                expect (assertion.first, juce::String (assertion.second));
        };
        rc::run (report, "audit1212 L56v-1: L5-2 전체 ON은 켜진 그룹의 수동 바이패스를 유지한다", allMicsOn);
        rc::run (report, "audit1212 L56v-2: L5-5 효과를 삭제하면 그룹 개수와 핫키 대상이 일치한다", deletedMember);
        rc::run (report, "audit1212 L56v-3: L6-3 이름을 바꾸면 열린 체인과 편집기에 반영된다", renamedOwner);
        rc::run (report, "audit1212 L56v-3b: L6-3 카드에서 연 편집기도 이름을 따라간다", renamedCardEditor);
        rc::run (report, "audit1212 L56v-3c: L6-3 억스·FX 이름을 바꿔도 열린 편집기가 따라간다", renamedAuxFxEditors);
        rc::run (report, "audit1212 L56v-4: L6-5 마이크를 삭제하고 추가해도 핫키 이름이 구별된다", newMicNames);
        rc::run (report, "audit1212 L56v-5: L6-7 무음 FX 탭에는 이전 탭의 레벨과 피크가 없다", fxTabMeter);
        rc::run (report, "audit1212 L56v-6: L6-9 트레이를 끄면 하단 안내와 최소화 동작이 일치한다", minimiseHint);
        rc::run (report, "audit1212 L56v-7: L5-3 L6-2 같은 OFF를 다시 보내도 카드·그룹 창·저장·소리가 일치한다", repeatedGroupOff);
    }
};

static Audit1212L56vTests audit1212L56vTests;
} // namespace
} // namespace gocue::tests
