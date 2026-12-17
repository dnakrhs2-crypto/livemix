// The 레코딩 window's marker lane as it is seen (gom 2026-12-17 마커): marker_lane.png, marker_naming.png (a name typed in
// place), marker_drag_off.png (a marker dragged off the lane), marker_scrolled.png (a band begun before the view, a name
// cut at its end) and marker_naming_end.png (a name typed near the view's end) when LIVEMIX_MARKER_SHOTS_DIR names a
// folder; passes without doing anything otherwise.
#include "studio/StudioController.h"
#include "LiveMixSettings.h"
#include "MixDocument.h"
#include "livemix017/r5/RecorderChecks.h"
#include "../livemix/src/ui/LiveMixLookAndFeel.h"
#include "../livemix/src/ui/MainComponent.h"
#include "../livemix/src/ui/studio/StudioStyle.h"
#include "../livemix/src/ui/studio/StudioTimeline.h"
#include "../livemix/src/ui/studio/StudioWindow.h"
#include <cmath>
#include <functional>
#include <stdexcept>
#include <windows.h>

namespace gocue::tests::studioMarkerShots
{
using namespace livemix;
using namespace livemix::studio;
namespace
{
constexpr double rate = 48000.0;

/** A mono take that looks like talk on the waveform: phrases of a few seconds with short pauses between. */
Clip talk (const juce::File& file, const juce::String& name, double at, double seconds, juce::int64 seed)
{
    const auto frames = (int) std::llround (seconds * rate);
    {
        juce::WavAudioFormat format;
        std::unique_ptr<juce::OutputStream> stream (file.createOutputStream());
        auto writer = format.createWriterFor (stream, juce::AudioFormatWriterOptions().withNumChannels (1)
            .withBitsPerSample (24).withSampleRate (rate));
        if (writer == nullptr) throw std::runtime_error ("marker shots: wav");
        juce::Random random (seed);
        juce::AudioBuffer<float> block (1, 4800);
        double phase = 0.0;
        int left = 0;
        float level = 0.0f;
        bool talking = false;
        for (int done = 0; done < frames;)
        {
            const int count = juce::jmin (block.getNumSamples(), frames - done);
            auto* out = block.getWritePointer (0);
            for (int i = 0; i < count; ++i)
            {
                if (left-- <= 0)
                {
                    talking = ! talking;
                    left = (int) (rate * (talking ? 1.2 + 2.8 * random.nextDouble() : 0.25 + 0.6 * random.nextDouble()));
                    level = talking ? 0.25f + 0.5f * random.nextFloat() : 0.0f;
                }
                const double t = (double) (done + i) / rate;
                const auto syllable = (float) std::pow (std::abs (std::sin (juce::MathConstants<double>::pi * 3.7 * t + 0.6 * std::sin (t))), 1.6);
                phase += juce::MathConstants<double>::twoPi * (150.0 + 40.0 * std::sin (t * 0.9)) / rate;
                out[i] = level * syllable * (0.7f * (float) std::sin (phase) + 0.3f * (random.nextFloat() * 2.0f - 1.0f))
                         + 0.004f * (random.nextFloat() * 2.0f - 1.0f);
            }
            if (! writer->writeFromAudioSampleBuffer (block, 0, count)) throw std::runtime_error ("marker shots: write");
            done += count;
        }
    }
    Clip c;
    c.file = file;
    c.name = name;
    c.fileChannels = 1;
    c.fileLength = frames;
    c.sourceStart = 0;
    c.length = frames;
    c.position = (Frames) std::llround (at * rate);
    return c;
}

juce::Component* findById (juce::Component& root, const juce::String& id)
{
    if (root.getComponentID() == id)
        return &root;
    for (auto* child : root.getChildren())
        if (auto* found = findById (*child, id))
            return found;
    return nullptr;
}

bool pumpUntil (const std::function<bool()>& done, int ms)
{
    return recording::checks::waitFor ([&]
    {
        MSG message {};
        while (PeekMessageW (&message, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage (&message);
            DispatchMessageW (&message);
        }
        return done();
    }, ms);
}
} // namespace

class MarkerShots final : public juce::UnitTest
{
public:
    MarkerShots() : UnitTest ("LiveMix Studio marker screenshots", "LiveMix") {}

    void runTest() override
    {
        beginTest ("the marker lane, a name typed in place, a marker dragged off, a scrolled view and a name typed at its end, written only on request");
        const auto destination = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_MARKER_SHOTS_DIR", {});
        if (destination.isEmpty())
        {
            expect (true);
            return;
        }
        const juce::File out (destination);
        expect (out.createDirectory().wasOk());

        recording::checks::Temp temp;
        LiveMixSettings settings (temp.path.getChildFile ("settings"));
        settings.setRecordingOptions ({ recording::Format::wav, 320, temp.path.getFullPathName().toStdString() });
        MixEngine mix ("Local\\LiveMix.MarkerShots." + juce::Uuid().toString());
        MixDocument doc (mix);
        mix.prepare (48000, 512, juce::BigInteger (3));
        doc.applyToEngine();
        while (doc.getSession().channels.size() < 2)
            doc.addChannel();
        doc.renameChannel (doc.getSession().channels[0].id, juce::String::fromUTF8 ("메인 마이크"));
        doc.renameChannel (doc.getSession().channels[1].id, juce::String::fromUTF8 ("서브 마이크"));
        LiveMixLookAndFeel theme;
        livemix::MainComponent main (doc, settings);
        main.setLookAndFeel (&theme);
        auto& window = main.getStudioWindow();
        auto& c = window.getController();
        const auto folder = temp.path.getChildFile ("Session");
        expect (folder.createDirectory().wasOk() && c.useFolder (folder).wasOk());
        window.open (&main);
        window.setSize (1200, 800);   // the size the window first opens at

        auto session = c.getSession();
        expect (session.tracks.size() >= 2);
        if (session.tracks.size() < 2)
            return;
        const auto mainTake = talk (folder.getChildFile (juce::String::fromUTF8 ("메인 마이크_01.wav")),
                                    juce::String::fromUTF8 ("메인 마이크_01"), 0.0, 97.0, 17);
        const auto subTake = talk (folder.getChildFile (juce::String::fromUTF8 ("서브 마이크_01.wav")),
                                   juce::String::fromUTF8 ("서브 마이크_01"), 14.0, 64.0, 29);
        expect (Edit::placeTake (session, session.tracks[0].id, mainTake) && Edit::placeTake (session, session.tracks[1].id, subTake));
        const auto file = folder.getChildFile (juce::String::fromUTF8 ("마커 시안.lmrec"));
        expect (SessionFile::save (session, file).wasOk() && c.open (file).wasOk());

        const auto marker = [&] (double seconds, const char* label)
        {
            return c.addMarker ((Frames) std::llround (seconds * rate), juce::String::fromUTF8 (label));
        };
        marker (3.0, "오프닝");
        marker (19.5, "첫 번째 사연");
        const auto ad = marker (41.0, "광고");
        marker (52.5, "두 번째 사연");
        marker (83.0, "마무리");
        expect (c.getSession().markers.size() == 5 && ! ad.isNull());
        c.setPlayhead ((Frames) std::llround (46.3 * rate));

        auto& content = *window.getContentComponent();
        auto* timeline = dynamic_cast<StudioTimeline*> (content.findChildWithID ("studio-timeline"));
        auto* field = dynamic_cast<juce::TextEditor*> (findById (content, "studio-marker-name"));
        expect (timeline != nullptr && field != nullptr);
        if (timeline == nullptr || field == nullptr)
            return;
        content.resized();
        timeline->setStart (0.0);

        // the waveforms are read on a background thread the first time they are drawn
        (void) content.createComponentSnapshot (content.getLocalBounds(), true, 1.0f, juce::SoftwareImageType());
        auto& peaks = mix.getStudio().getPeaks();
        std::vector<float> mins, maxs;
        expect (pumpUntil ([&] { return peaks.get (mainTake.file, 0, mainTake.length, 100, 0, mins, maxs)
                                        && peaks.get (subTake.file, 0, subTake.length, 100, 0, mins, maxs); }, 15000));

        const auto shoot = [&] (const juce::String& shot)
        {
            pumpUntil ([] { return false; }, 150);   // the text field's caret and layout settle
            content.repaint();
            juce::Image image (juce::Image::ARGB, content.getWidth(), content.getHeight(), true, juce::SoftwareImageType());
            {
                juce::Graphics g (image);
                g.drawImageAt (content.createComponentSnapshot (content.getLocalBounds(), true, 1.0f, juce::SoftwareImageType()), 0, 0);
            }
            auto output = out.getChildFile (shot + ".png").createOutputStream();
            if (output != nullptr) { output->setPosition (0); output->truncate(); }
            expect (output != nullptr && juce::PNGImageFormat().writeImageToStream (image, *output));
        };
        const auto xOf = [&] (double seconds) { return (float) ((seconds - timeline->getStart()) * timeline->getPixelsPerSecond()); };
        const float laneY = (float) look::rulerHeight + (float) look::markerHeight * 0.5f;
        const auto event = [&] (juce::Point<float> at, juce::Point<float> down, int mods, bool dragged, int clicks)
        {
            const auto now = juce::Time::getCurrentTime();
            return juce::MouseEvent (juce::Desktop::getInstance().getMainMouseSource(), at, juce::ModifierKeys (mods), 1.0f,
                                     0, 0, 0, 0, timeline, timeline, now, down, now, clicks, dragged);
        };

        // 1: the lane as it is used, 2: a name typed in place, 3: a marker dragged off the lane (gone when let go)
        shoot ("marker_lane");
        const juce::Point<float> onAd { xOf (41.0), laneY };
        timeline->mouseDoubleClick (event (onAd, onAd, 0, false, 2));
        expect (timeline->isNamingMarker());
        field->insertTextAtCaret (juce::String::fromUTF8 ("중간 광고"));   // typed over the name chosen
        shoot ("marker_naming");
        expect (field->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey)));
        expect (pumpUntil ([&] { return ! timeline->isNamingMarker(); }, 3000));
        const int pressed = juce::ModifierKeys::leftButtonModifier;
        timeline->mouseDown (event (onAd, onAd, pressed, false, 1));
        timeline->mouseDrag (event ({ onAd.x + 30.0f, laneY + 10.0f }, onAd, pressed, true, 1));
        timeline->mouseDrag (event ({ onAd.x + 60.0f, laneY + 46.0f }, onAd, pressed, true, 1));
        shoot ("marker_drag_off");
        timeline->mouseDrag (event ({ onAd.x, laneY }, onAd, pressed, true, 1));
        timeline->mouseUp (event ({ onAd.x, laneY }, onAd, 0, true, 1));

        // 4: zoomed in and scrolled into 첫 번째 사연's band - its name at the lane's left edge - with 두 번째 사연 near the
        // view's end, its name cut with '…'; 5: that one named in place - the field before its diamond, which stays in sight
        timeline->zoom (33.0 / timeline->getPixelsPerSecond(), 0.0f);
        timeline->setStart (52.5 - (timeline->getWidth() - 50) / timeline->getPixelsPerSecond());
        shoot ("marker_scrolled");
        const juce::Point<float> onSecond { xOf (52.5), laneY };
        timeline->mouseDoubleClick (event (onSecond, onSecond, 0, false, 2));
        expect (timeline->isNamingMarker());
        shoot ("marker_naming_end");
        expect (field->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey)));
        expect (pumpUntil ([&] { return ! timeline->isNamingMarker(); }, 3000));
        window.closeButtonPressed();
    }
};

static MarkerShots markerShots;
} // namespace gocue::tests::studioMarkerShots
