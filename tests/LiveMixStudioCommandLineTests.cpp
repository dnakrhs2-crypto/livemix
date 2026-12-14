#include "../livemix/src/ui/MainComponent.h"
#include "ui/studio/StudioToolbar.h"
#include "ui/studio/StudioWindow.h"
#include "studio/StudioController.h"
#include "LiveMixI18nShots.h"
#include "livemix017/r5/RecorderChecks.h"

namespace gocue::tests
{
namespace
{
using namespace livemix;
using namespace livemix::studio;

class StudioCommandLineTests final : public juce::UnitTest
{
public:
    StudioCommandLineTests() : UnitTest ("LiveMix Studio command-line sessions", "LiveMix") {}

    void runTest() override
    {
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine engine ("Local\\LiveMix.Studio." + juce::Uuid().toString());
        engine.prepare (48000, 64);
        MixDocument doc (engine);
        ObsPluginActions obs;
        obs.roots = [root = temp.path] { return ObsPluginInstaller::Roots { root, root, root, [] { return false; }, {} }; };
        livemix::MainComponent main (doc, settings, obs);
        main.setSafeMode (true);
        const auto quoted = [] (const juce::File& f) { return f.getFullPathName().quoted(); };
        const auto mix = temp.path.getChildFile (juce::String::fromUTF8 ("방송 세션.livemix"));
        const auto first = temp.path.getChildFile (juce::String::fromUTF8 ("첫 녹음.LMREC"));
        const auto second = temp.path.getChildFile ("Session 2.lmrec");

        beginTest ("a quoted .LMREC waits for the last mix at startup and uses its mic channels");
        MixSession last;
        last.addChannel ("Vocal");
        expect (last.save (mix).wasOk() && SessionFile::save ({}, first).wasOk() && SessionFile::save ({}, second).wasOk());
        settings.setLastSessionFile (mix);
        expect (! main.openFromCommandLine ("--safe-mode " + quoted (first)));
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        expect (! doc.hasFile() && ! window.isVisible() && ! c.hasFile());
        main.openSession (settings.getLastSessionFile());
        const auto waitForFile = [&] (const juce::File& file)
        {
            return recording::checks::waitFor ([&]
            {
                i18nshots::dispatch();
                return window.isVisible() && c.getFile() == file;
            }, 5000);
        };
        expect (waitForFile (first) && doc.getFile() == mix && ! c.isDirty());
        const auto mic = last.channels.front().id;
        expect (c.getSession().findTrack (mic) != nullptr);
        if (! c.hasFile() || ! c.getSession().findTrack (mic)) return;

        beginTest ("double-clicking the same file keeps unsaved edits and the edit cursor");
        const auto generation = c.getSessionGeneration();
        c.setMute (mic, true);
        c.setPlayhead (400);
        expect (! main.openFromCommandLine (quoted (first)));
        expect (c.isDirty() && c.getSessionGeneration() == generation && c.getPlayhead() == 400);

        beginTest ("opening another recording saves the visible session and leaves the mix in place");
        expect (! main.openFromCommandLine (quoted (second)));
        expect (window.isVisible() && c.getFile() == second && doc.getFile() == mix);
        Session saved;
        expect (SessionFile::load (first, saved).wasOk() && saved.findTrack (mic) && saved.findTrack (mic)->mute);

        beginTest ("a different recording cannot replace a take in progress");
        c.setRecArm (mic, true);
        expect (c.record().isEmpty() && c.isRecording());
        main.openFromCommandLine (quoted (first));
        expect (c.isRecording() && c.getFile() == second && window.isVisible());
        juce::AudioBuffer<float> out (2, 64);
        engine.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64);
        c.stop();

        beginTest ("a named .livemix is recognised after a recording and both files open");
        const auto named = temp.path.getChildFile (juce::String::fromUTF8 ("다른 방송.livemix"));
        expect (last.save (named).wasOk());
        expect (main.openFromCommandLine (quoted (first) + " " + quoted (named)));
        expect (doc.getFile() == named && c.getFile() == first);

        beginTest ("missing and damaged recordings leave the session in place and show the file in the warning");
        auto* toolbar = dynamic_cast<StudioToolbar*> (i18nshots::findComponent (window, [] (auto& component)
        {
            return dynamic_cast<StudioToolbar*> (&component) != nullptr;
        }));
        const auto broken = temp.path.getChildFile ("Broken.lmrec");
        expect (broken.replaceWithText ("{"));
        for (const auto& file : { temp.path.getChildFile ("Missing.lmrec"), broken })
        {
            main.openFromCommandLine (quoted (file));
            expect (c.getFile() == first && toolbar && toolbar->getMessage().contains (file.getFullPathName()));
        }

        beginTest ("a backup and its original are distinct files even though both save to the original");
        expect (SessionFile::backup (c.getSession(), first, juce::Time::getCurrentTime()).wasOk());
        const auto backups = first.getSiblingFile ("Session File Backups").findChildFiles (juce::File::findFiles, false, "*.lmrec");
        expect (backups.size() == 1);
        if (backups.isEmpty()) return;
        main.openFromCommandLine (quoted (backups[0]));
        expect (c.isFromBackup() && c.getFile() == first);
        const auto backupGeneration = c.getSessionGeneration();
        main.openFromCommandLine (quoted (backups[0]));
        expect (c.getSessionGeneration() == backupGeneration);
        main.openFromCommandLine (quoted (first));
        expect (! c.isFromBackup() && c.getFile() == first);

        beginTest ("an unsaved session can cancel the switch and a double-click during a question waits for the answer");
        c.newSession();
        c.setMute (mic, true);
        main.openFromCommandLine (quoted (second));
        auto* question = dynamic_cast<juce::AlertWindow*> (juce::Component::getCurrentlyModalComponent());
        expect (question && ! c.hasFile() && c.isDirty());
        if (! question) return;
        question->exitModalState (0);
        i18nshots::dispatch();
        expect (window.isVisible() && ! c.hasFile() && c.isDirty());
        window.closeButtonPressed();
        question = dynamic_cast<juce::AlertWindow*> (juce::Component::getCurrentlyModalComponent());
        expect (question != nullptr);
        if (! question) return;
        main.openFromCommandLine (quoted (first));
        expect (question == juce::Component::getCurrentlyModalComponent() && ! c.hasFile());
        question->exitModalState (2);   // discard the unsaved session
        expect (waitForFile (first) && doc.getFile() == named);

        beginTest ("with the window closed the same file is read again: a newer copy shows and every ● is off");
        c.setRecArm (mic, true);
        expect (c.getSession().findTrack (mic) != nullptr && c.getSession().findTrack (mic)->recArm);
        window.closeButtonPressed();   // a session with its file saves itself on the way out
        i18nshots::dispatch();
        expect (! window.isVisible() && ! c.isDirty());
        Session newer;
        expect (SessionFile::load (first, newer).wasOk() && newer.findTrack (mic) != nullptr);
        if (newer.findTrack (mic) == nullptr) return;
        const bool muted = ! newer.findTrack (mic)->mute;
        newer.findTrack (mic)->mute = muted;   // a newer copy over the same file, e.g. edited on another PC
        expect (SessionFile::save (newer, first).wasOk());
        const auto closedGeneration = c.getSessionGeneration();
        main.openFromCommandLine (quoted (first));
        expect (waitForFile (first) && c.getSessionGeneration() != closedGeneration && ! c.isDirty());
        const auto* track = c.getSession().findTrack (mic);
        expect (track != nullptr && track->mute == muted && ! track->recArm);
    }
};

static StudioCommandLineTests studioCommandLineTests;
}
}
