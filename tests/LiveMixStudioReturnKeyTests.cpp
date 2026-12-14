#include "../livemix/src/ui/MainComponent.h"
#include "../livemix/src/ui/studio/StudioKeys.h"
#include "../livemix/src/ui/studio/StudioTimeline.h"
#include "../livemix/src/ui/studio/StudioWindow.h"
#include "studio/StudioController.h"
#include "livemix017/r5/RecorderChecks.h"

namespace gocue::tests
{
namespace
{
using namespace livemix;
using namespace livemix::studio;
constexpr int returnRate = 48000;

/** 레코딩 window: Enter goes to the start of the timeline (gom 2026-12-14 "레코딩에서 엔터 누르면 타임라인 맨앞으로"). */
class StudioReturnKeyTests final : public juce::UnitTest
{
public:
    StudioReturnKeyTests() : UnitTest ("LiveMix Studio Enter to the start", "LiveMix") {}

    void runTest() override
    {
        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path);
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine engine ("Local\\LiveMix.Studio.Return." + juce::Uuid().toString());
        MixDocument doc (engine);
        engine.prepare (returnRate, 64);
        doc.applyToEngine();
        const auto mic = doc.addChannel();
        livemix::MainComponent main (doc, settings);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        const auto folder = temp.path.getChildFile ("Return");
        expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
        window.open (&main);
        auto& content = *window.getContentComponent();
        auto* timeline = dynamic_cast<StudioTimeline*> (content.findChildWithID ("studio-timeline"));
        expect (timeline != nullptr && window.isVisible() && c.getSession().findTrack (mic) != nullptr);
        if (timeline == nullptr) return;
        const juce::KeyPress enter (juce::KeyPress::returnKey);
        juce::AudioBuffer<float> out (2, 64);
        const auto render = [&] { engine.renderBlock (nullptr, 0, out.getArrayOfWritePointers(), 2, 64); };

        beginTest ("stopped: Enter puts the playhead at 0 and scrolls the view back to the start");
        c.setPlayhead (200 * returnRate);
        timeline->setStart (150.0);
        expect (timeline->getStart() > 0.0);
        expect (content.keyPressed (enter));
        expectEquals (c.getPlayhead(), (Frames) 0);
        expectEquals (timeline->getStart(), 0.0);
        expect (! c.isPlaying() && ! c.isRecording());

        beginTest ("playing: Enter stops the playback at 0");
        c.setPlayhead (5 * returnRate);
        c.togglePlay();
        render();
        render();
        expect (c.isPlaying() && c.getPlayhead() > 5 * returnRate);
        expect (content.keyPressed (enter));
        expect (! c.isPlaying());
        expectEquals (c.getPlayhead(), (Frames) 0);

        beginTest ("recording: Enter leaves the take running where it is");
        c.setPlayhead (5 * returnRate);
        c.setRecArm (mic, true);
        expect (c.record().isEmpty() && c.isRecording());
        render();
        render();
        expect (content.keyPressed (enter));
        expect (c.isRecording() && c.getPlayhead() >= 5 * returnRate);
        c.stop();
        expect (! c.isRecording());

        beginTest ("Enter cannot be 레코딩 녹음 시작, and one stored by an older version records with R");
        expect (windowUsesKey (enter));
        expect (! windowUsesKey (juce::KeyPress (juce::KeyPress::returnKey, juce::ModifierKeys::shiftModifier, 0)));
        settings.setStudioRecordHotkey ("return");
        expectEquals (settings.getStudioRecordHotkey(), juce::String ("R"));
        c.setPlayhead (5 * returnRate);
        expect (c.getSession().findTrack (mic) != nullptr && c.getSession().findTrack (mic)->recArm);
        expect (content.keyPressed (enter));   // the ● is still on: Enter goes to the start, no take
        expect (! c.isRecording());
        expectEquals (c.getPlayhead(), (Frames) 0);
        settings.setStudioRecordHotkey ("R");
    }
};

static StudioReturnKeyTests studioReturnKeyTests;
}
}
