#include "../livemix/src/ui/MainComponent.h"
#include "ui/LiveMixLookAndFeel.h"
#include "ui/SettingsDialog.h"

namespace gocue::tests
{
using namespace livemix;
namespace
{
    struct AddLockFolder
    {
        juce::File path = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getNonexistentChildFile ("LiveMixAddLock-" + juce::Uuid().toString(), {}, false);
        AddLockFolder() { path.createDirectory(); }
        ~AddLockFolder() { path.deleteRecursively(); }
    };

    juce::Component* findWithId (juce::Component& root, const juce::String& id)
    {
        if (root.getComponentID() == id) return &root;
        for (auto* child : root.getChildren())
            if (auto* found = findWithId (*child, id)) return found;
        return nullptr;
    }

    juce::Button* findButtonSaying (juce::Component& root, const juce::String& text)
    {
        if (auto* button = dynamic_cast<juce::Button*> (&root); button != nullptr && button->getButtonText() == text)
            return button;
        for (auto* child : root.getChildren())
            if (auto* found = findButtonSaying (*child, text)) return found;
        return nullptr;
    }

    juce::Label* findLabelSaying (juce::Component& root, const juce::String& text)
    {
        if (auto* label = dynamic_cast<juce::Label*> (&root); label != nullptr && label->getText() == text)
            return label;
        for (auto* child : root.getChildren())
            if (auto* found = findLabelSaying (*child, text)) return found;
        return nullptr;
    }

    // the main window as the app builds it, on settings in a temporary folder and without the machine's devices
    struct AddLockRig
    {
        AddLockFolder folder;
        LiveMixSettings settings { folder.path };
        MixEngine engine { "Local\\LiveMix.AddLock.UI." + juce::Uuid().toString() };
        MixDocument document { engine };
        ObsPluginActions actions;
        std::unique_ptr<MainComponent> main;

        explicit AddLockRig (bool locked)
        {
            settings.setMicMuteHotkey ({});
            settings.setFxMuteHotkey ({});
            settings.setWindowHotkey ({});
            settings.setMicAllMuteHotkey ({});
            settings.setFxAllMuteHotkey ({});
            settings.setChannelAddLock (locked);
            settings.saveIfNeeded();
            engine.prepare (48000, 120);
            auto& manager = engine.getDeviceManager();
            while (! manager.getAvailableDeviceTypes().isEmpty())
                manager.removeAudioDeviceType (manager.getAvailableDeviceTypes().getLast());
            document.applyToEngine();
            actions.roots = [path = folder.path] { return ObsPluginInstaller::Roots { path, path, path, [] { return false; }, {} }; };
            actions.elevate = [] (juce::String&) { return ObsPluginInstaller::Result::needsElevation; };
            main = std::make_unique<MainComponent> (document, settings, actions);
            main->setSize (1300, 900);
        }
        ~AddLockRig() { SettingsDialog::closeIfOpen(); }

        juce::Button* mic() { return findButtonSaying (*main, tr ("+ 마이크 채널 추가")); }
        juce::Button* aux() { return findButtonSaying (*main, tr ("+ 억스 채널 추가")); }
        juce::ToggleButton* openSettings()
        {
            main->menuItemSelected (1, 2);
            auto& desktop = juce::Desktop::getInstance();
            for (int i = 0; i < desktop.getNumComponents(); ++i)
                if (auto* tick = dynamic_cast<juce::ToggleButton*> (findWithId (*desktop.getComponent (i), "channel-add-lock")))
                    return tick;
            return nullptr;
        }
    };
}

/** 설정 '채널 추가 버튼 잠금' (gom 2026-12-14 "이거 활성화하면 마이크채널추가 + 억스채널추가 + 클릭 안되게해"). */
class LiveMixChannelAddLockTests : public juce::UnitTest
{
public:
    LiveMixChannelAddLockTests() : UnitTest ("LiveMix channel add lock", "LiveMix") {}

    void runTest() override
    {
        beginTest ("the lock is off by default and is kept across starts");
        {
            AddLockFolder folder;
            {
                LiveMixSettings fresh (folder.path);
                expect (! fresh.getChannelAddLock());
            }
            for (bool on : { true, false, true })
            {
                {
                    LiveMixSettings settings (folder.path);
                    settings.setChannelAddLock (on);
                    settings.saveIfNeeded();
                }
                LiveMixSettings saved (folder.path);
                expect (saved.getChannelAddLock() == on);
            }
        }

        LiveMixLookAndFeel look;
        struct RestoreLook
        {
            juce::LookAndFeel* previous = &juce::LookAndFeel::getDefaultLookAndFeel();
            ~RestoreLook() { juce::LookAndFeel::setDefaultLookAndFeel (previous); }
        } restore;
        juce::LookAndFeel::setDefaultLookAndFeel (&look);

        beginTest ("ticking it greys out both add buttons at once, saved; unticking frees them");
        {
            AddLockRig rig (false);
            auto* mic = rig.mic();
            auto* aux = rig.aux();
            expect (mic != nullptr && aux != nullptr);
            if (mic == nullptr || aux == nullptr) return;
            expect (mic->isEnabled() && aux->isEnabled());
            auto* tick = rig.openSettings();
            expect (tick != nullptr);
            if (tick == nullptr) return;
            expect (! tick->getToggleState());
            expectEquals (tick->getButtonText(), tr ("채널 추가 버튼 잠금"));
            tick->setToggleState (true, juce::sendNotificationSync);
            expect (! mic->isEnabled() && ! aux->isEnabled());
            expectEquals (mic->getTooltip(), tr ("채널 추가 버튼 잠금"));
            expectEquals (aux->getTooltip(), tr ("채널 추가 버튼 잠금"));
            expect (LiveMixSettings (rig.folder.path).getChannelAddLock(), "saved as soon as it is ticked");
            tick->setToggleState (false, juce::sendNotificationSync);
            expect (mic->isEnabled() && aux->isEnabled());
            expect (mic->getTooltip().isEmpty() && aux->getTooltip().isEmpty());
            expect (! LiveMixSettings (rig.folder.path).getChannelAddLock());
        }

        beginTest ("a saved lock greys them out from the start; unlocked, the limits still grey out their own button");
        {
            AddLockRig rig (true);
            auto* mic = rig.mic();
            auto* aux = rig.aux();
            expect (mic != nullptr && aux != nullptr);
            if (mic == nullptr || aux == nullptr) return;
            expect (! mic->isEnabled() && ! aux->isEnabled());
            for (int i = 0; i < MixSession::maxAux; ++i)
                expect (! rig.document.addAux().isNull());
            expect (! mic->isEnabled() && ! aux->isEnabled());
            expectEquals (aux->getTooltip(), tr ("채널 추가 버튼 잠금"));
            auto* tick = rig.openSettings();
            expect (tick != nullptr && tick->getToggleState());
            if (tick == nullptr) return;
            tick->setToggleState (false, juce::sendNotificationSync);
            expect (mic->isEnabled() && ! aux->isEnabled());
            expectEquals (aux->getTooltip(), trf ("억스 채널은 최대 {0}개입니다", MixSession::maxAux));
        }

        beginTest ("the tick sits right under the monitoring-off tick, the 레코딩 rows below it and the last row inside");
        {
            AddLockRig rig (false);
            auto* tick = rig.openSettings();
            expect (tick != nullptr && tick->getParentComponent() != nullptr);
            if (tick == nullptr || tick->getParentComponent() == nullptr) return;
            auto& content = *tick->getParentComponent();
            auto* monitor = findWithId (content, "monitor-off-button");
            auto* recording = findLabelSaying (content, tr ("레코딩"));
            expect (monitor != nullptr && recording != nullptr);
            if (monitor == nullptr || recording == nullptr) return;
            expectEquals (tick->getY(), monitor->getBottom());
            expectEquals (tick->getHeight(), monitor->getHeight());
            expectEquals (tick->getX(), monitor->getX());
            expectGreaterOrEqual (recording->getY(), tick->getBottom());
            int lowest = 0;
            for (auto* child : content.getChildren())
                if (child->isVisible() && ! child->getBounds().isEmpty())
                    lowest = juce::jmax (lowest, child->getBottom());
            expectLessOrEqual (lowest, content.getHeight());
        }
    }
};

static LiveMixChannelAddLockTests liveMixChannelAddLockTests;
}
