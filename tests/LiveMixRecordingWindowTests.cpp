#include <map>
#include "ui/RecordingWindow.h"
#include "ui/CollabWindow.h"
#include "ui/MasterCard.h"
#include "ui/LiveMixLookAndFeel.h"
#include "../livemix/src/ui/MainComponent.h"
#include <thread>

namespace gocue::tests
{
namespace
{
using namespace livemix;
namespace c = livemix::collab::contracts;
using State = collab::CollabSession::State;
struct R10Folder
{
    juce::File file = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("LiveMixR10-" + juce::Uuid().toString());
    R10Folder() { file.createDirectory(); }
    ~R10Folder() { file.deleteRecursively(); }
};
struct R10Theme
{
    juce::LookAndFeel* previous = &juce::LookAndFeel::getDefaultLookAndFeel();
    LiveMixLookAndFeel look;
    R10Theme() { juce::LookAndFeel::setDefaultLookAndFeel (&look); }
    ~R10Theme() { juce::LookAndFeel::setDefaultLookAndFeel (previous); }
};
template<class T> T& control (juce::Component& parent, const char* id)
{
    return *dynamic_cast<T*> (parent.findChildWithID (id));
}
collab::CollabSession::Snapshot room (bool connected = true)
{
    collab::CollabSession::Snapshot s;
    s.state = connected ? State::connected : State::hostWaiting;
    s.isHost = true; s.code = "4827"; s.selfId = 11; s.myNick = ko ("하람");
    s.roomMode = c::RoomMode::v2; s.nativeAvailable = s.signalingConnected = true;
    s.routeFirst = 2;
    s.timeLimit.canEdit = true;   // what getSnapshot gives a host in a room
    s.personCount = connected ? 3 : 1;
    auto& self = s.people[1]; self.participantId = 11; self.isSelf = self.isHost = true; self.nickname = ko ("하람");
    self.kind = c::ParticipantKind::native; self.state = c::ConnectionState::connected;
    auto& native = s.people[2]; native.participantId = 22; native.slot = 1; native.nickname = ko ("윤슬");
    native.kind = c::ParticipantKind::native; native.state = c::ConnectionState::connected; native.estimatedOneWayMs = 18;
    auto& web = s.people[0]; web.participantId = 33; web.slot = 2; web.nickname = ko ("하늘");
    web.kind = c::ParticipantKind::web; web.state = c::ConnectionState::connected; web.estimatedOneWayMs = 46;
    s.kickableWebId = connected ? 33 : 0;
    if (! connected)
    {
        const auto me = self; s.people = {}; s.people[0] = me;
        s.canCreateWebInvite = true;
        s.webInviteUrl = "https://dnakrhs2-crypto.github.io/livemix-join/#v=2&code=4827&invite="
                         + juce::String::repeatedString ("a", 64) + "&generation=1";
        s.webInviteQrUrl = s.webInviteUrl;
    }
    return s;
}
}

class LiveMixRecordingWindowTests : public juce::UnitTest
{
public:
    LiveMixRecordingWindowTests() : UnitTest ("LiveMix Recorder window and R10 controls", "LiveMix") {}
    void runTest() override
    {
        R10Theme theme;
        R10Folder folder;
        LiveMixSettings settings (folder.file.getChildFile ("settings"));
        settings.setCollabNick (ko ("하람"));
        recording::Options options;
        options.directoryUtf8 = ko ("C:\\Users\\하람\\Documents\\LiveMix 녹음").toStdString(); // mock path; the injected start writes nothing
        settings.setRecordingOptions (options);

        beginTest ("WAV and MP3 settings, saved bitrates, and a successful start closes only after recording");
        int starts = 0, stops = 0, hides = 0;
        bool accepted = true;
        recording::Options started;
        RecordingPanel::Actions actions;
        actions.start = [&] (const auto& value) { ++starts; started = value; return accepted; };
        actions.stop = [&] { ++stops; }; actions.hide = [&] { ++hides; };
        RecordingPanel panel (settings, actions);
        expectEquals (panel.getWidth(), 420); expectEquals (panel.getHeight(), 304);
        expect (control<Chip> (panel, "format-wav").getToggleState());
        expect (! control<Chip> (panel, "bitrate-320").isEnabled());
        capture (panel, "rec-wav");
        control<Chip> (panel, "format-mp3").onClick();
        for (int rate : { 128, 256, 320 })
        {
            const auto id = "bitrate-" + juce::String (rate);
            auto& chip = control<Chip> (panel, id.toRawUTF8());
            expect (chip.isEnabled()); chip.onClick();
            LiveMixSettings reloaded (folder.file.getChildFile ("settings"));
            expect (reloaded.getRecordingOptions().format == recording::Format::mp3);
            expectEquals ((int) reloaded.getRecordingOptions().mp3Kbps, rate);
            expectEquals (juce::String (reloaded.getRecordingOptions().directoryUtf8), juce::String (options.directoryUtf8));
        }
        capture (panel, "rec-mp3");
        auto& record = control<RecordingButton> (panel, "record"); record.onClick();
        expectEquals (starts, 1); expectEquals (hides, 0); expect (! record.isEnabled());
        expect (started.format == recording::Format::mp3 && started.mp3Kbps == 320);
        recording::Snapshot snap; snap.state = recording::State::starting; snap.options = started;
        panel.setSnapshot (snap); expectEquals (hides, 0); expect (! control<Chip> (panel, "format-wav").isEnabled());
        snap.state = recording::State::recording; snap.elapsedSeconds = 5025;
        snap.fileCount = 1;
        snap.files[0].pathUtf8 = folder.file.getChildFile ("LiveMix_2026-10-26_14-05-33.mp3").getFullPathName().toStdString();
        panel.setSnapshot (snap); expectEquals (hides, 1);
        panel.setSnapshot (snap); expectEquals (hides, 1);
        expectEquals (record.getButtonText(), ko ("녹음 중지"));
        expectEquals (control<juce::Label> (panel, "elapsed").getText(), juce::String ("01:23:45"));
        for (const auto* id : { "format-wav", "format-mp3", "bitrate-128", "bitrate-256", "bitrate-320", "change-directory" })
            expect (! panel.findChildWithID (id)->isEnabled(), id);
        capture (panel, "rec-recording");
        RecordingPanel reopened (settings, actions); reopened.setSnapshot (snap);
        expectEquals (hides, 1); expectEquals (control<RecordingButton> (reopened, "record").getButtonText(), ko ("녹음 중지"));
        reopened.keyPressed (juce::KeyPress (juce::KeyPress::escapeKey)); expectEquals (stops, 0);
        record.onClick(); expectEquals (stops, 1); expect (! record.isEnabled());
        snap.state = recording::State::stopping; panel.setSnapshot (snap); expect (! record.isEnabled());
        snap.state = recording::State::idle; panel.setSnapshot (snap);
        expect (control<Chip> (panel, "format-wav").isEnabled()); expectEquals (record.getButtonText(), ko ("녹음"));

        beginTest ("failed opens stay in the window with one error line, then allow another start");
        const int before = hides;
        accepted = false; record.onClick();
        expectEquals (hides, before); expect (panel.findChildWithID ("recording-error")->isVisible());
        capture (panel, "rec-error");
        accepted = true; record.onClick();
        snap.state = recording::State::error; snap.error = recording::Error::openFailed;
        snap.errorDetail = "private diagnostic"; panel.setSnapshot (snap);
        expectEquals (hides, before); expect (panel.findChildWithID ("recording-error")->isVisible());
        expect (! control<juce::Label> (panel, "recording-error").getText().contains ("diagnostic"));
        expect (record.isEnabled());
        checkDirectories (settings);
        checkMaster (settings);
        checkCollab (settings);
        checkShortCollab (settings);
        checkEngine (settings, folder.file);
    }

private:
    void layout (juce::Component& parent)
    {
        for (auto* child : parent.getChildren())
        {
            if (! child->isVisible()) continue;
            const auto id = child->getComponentID();
            expect (! child->getBounds().isEmpty(), "empty " + id);
            expect (parent.getLocalBounds().contains (child->getBounds()), "outside " + id + ": " + child->getBounds().toString());
            for (auto* other : parent.getChildren())
                if (other != child && other->isVisible()) expect (! child->getBounds().intersects (other->getBounds()), "overlap " + id + "/" + other->getComponentID());
        }
    }
    void capture (juce::Component& panel, const juce::String& name)
    {
        layout (panel);
        const auto path = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_R10_SCREENSHOT_DIR", {});
        for (float scale : { 1.0f, 1.25f, 1.5f })
        {
            const auto image = panel.createComponentSnapshot (panel.getLocalBounds(), true, scale);
            expect (image.isValid()); expectEquals (image.getWidth(), juce::roundToInt (panel.getWidth() * scale));
            expectEquals (image.getHeight(), juce::roundToInt (panel.getHeight() * scale));
            if (path.isEmpty()) continue;
            const juce::File directory (path); expect (directory.createDirectory().wasOk());
            juce::FileOutputStream output (directory.getChildFile (name + "-" + juce::String ((int) (scale * 100)) + ".png"));
            expect (output.openedOk());
            if (output.openedOk())
            {
                output.setPosition (0); output.truncate();
                expect (juce::PNGImageFormat().writeImageToStream (image, output));
            }
        }
    }
    void checkDirectories (LiveMixSettings& settings)
    {
        beginTest ("recording paths keep the drive and last folder, with only a long last folder shortened at its end");
        const auto saved = settings.getRecordingOptions();
        const juce::String paths[] {
            ko ("C:\\Users\\하람\\OneDrive\\문서\\LiveMix 녹음"),
            ko ("C:\\Users\\김하람\\Documents\\LiveMix 녹음"),
            ko ("D:\\LiveMix 녹음"),
            ko ("C:\\Users\\하람\\Documents\\LiveMix 녹음 ") + juce::String::repeatedString (ko ("아주 긴 마지막 폴더 "), 8).trimEnd()
        };
        const char* names[] { "onedrive", "documents", "short", "long-folder" };
        RecordingPanel panel (settings, {});
        for (int i = 0; i < 4; ++i)
        {
            auto options = saved; options.directoryUtf8 = paths[i].toStdString();
            settings.setRecordingOptions (options);
            for (bool live : { false, true })
            {
                recording::Snapshot snapshot;
                snapshot.state = live ? recording::State::recording : recording::State::idle;
                snapshot.options = options;
                panel.setSnapshot (snapshot);
                auto& label = control<juce::Label> (panel, "directory");
                const auto shown = label.getText();
                expectEquals (label.getTooltip(), paths[i]);
                expect (juce::GlyphArrangement::getStringWidthInt (label.getFont(), shown) <= label.getWidth());
                if (i == 2) expectEquals (shown, paths[i]);
                else
                {
                    expect (shown.startsWith ("C:\\") && shown.contains (ko ("…")), shown);
                    if (i < 2) expect (shown.endsWith (ko ("\\LiveMix 녹음")), shown);
                    else
                    {
                        expect (shown.contains (ko ("\\LiveMix 녹음 ")) && shown.endsWith (ko ("…")), shown);
                        expect (shown.dropLastCharacters (1).contains (ko ("…")), "middle and final elision: " + shown);
                    }
                }
                // Every displayed run comes from the original path, in order; only the ellipsis is added.
                int position = 0;
                for (const auto& run : juce::StringArray::fromTokens (shown, ko ("…"), ""))
                {
                    if (run.isEmpty()) continue;
                    const int found = paths[i].indexOf (position, run);
                    expect (found >= position, shown);
                    position = found + run.length();
                }
                capture (panel, juce::String ("rec-path-") + names[i] + (live ? "-recording" : "-idle"));
            }
        }
        settings.setRecordingOptions (saved);
    }
    void checkMaster (LiveMixSettings&)
    {
        beginTest ("master recording button shows minutes or hours and opens the recording action in all forms");
        MixEngine engine ("Local\\LiveMixR10Master-" + juce::Uuid().toString());
        MixDocument document (engine);
        document.getSession().device = { "ASIO", "Fixture", "Fixture", 128, 48000.0 };
        document.getSession().master.sendToObs = true;
        MasterCard master (document); master.setDeviceChannels ({ "1", "2", "3", "4" });
        master.pushMeter ({ 0.3f, 0.2f });
        master.setLatency (12.4, 128, 48000); master.setObsStatus (MasterCard::ObsStatus::connected);
        int opens = 0; master.onOpenRecording = [&] { ++opens; };
        auto& button = control<RecordingButton> (master, "recording");
        button.onClick(); expectEquals (opens, 1); expect (! button.red);
        expectEquals (recordingElapsedText (65), juce::String ("01:05"));
        expectEquals (recordingElapsedText (3599), juce::String ("59:59"));
        expectEquals (recordingElapsedText (3600), juce::String ("01:00:00"));
        std::map<juce::String, juce::String> idleLayout;
        for (bool live : { false, true })
        {
            recording::Snapshot s; s.state = live ? recording::State::recording : recording::State::idle; s.elapsedSeconds = 5025;
            master.setRecordingSnapshot (s); expect (button.red == live);
            expectEquals (button.getButtonText(), live ? juce::String ("01:23:45") : ko ("간단 레코딩"));
            for (int width : { 364, 428, 960, 1400 })
                for (bool folded : { false, true })
                {
                    master.setStrip (folded); master.setSize (width, master.getPreferredHeight (width));
                    expect (button.isVisible());
                    expect (master.getLocalBounds().contains (button.getBounds()));
                    const auto key = juce::String (width) + (folded ? " strip" : "");
                    juce::Button* lufs = nullptr; juce::Button* chain = nullptr;
                    for (auto* child : master.getChildren())
                        if (auto* b = dynamic_cast<juce::Button*> (child))
                        {
                            if (b->getButtonText() == "LUFS") lufs = b;
                            if (b->getButtonText() == ko ("체인 열기")) chain = b;
                        }
                    expect (lufs != nullptr && chain != nullptr); if (lufs == nullptr || chain == nullptr) continue;
                    // Approved A: right beside LUFS in every form that shows LUFS; the chain button gives way first.
                    if (lufs->isVisible())
                        expect (button.getX() == lufs->getRight() + 8 && button.getY() == lufs->getY(), "record beside LUFS at " + key);
                    if (chain->isVisible()) expect (lufs->isVisible(), "the chain button outlasts LUFS at " + key);
                    // A running recording's longer time moves or hides nothing else.
                    const auto layout = (lufs->isVisible() ? lufs->getBounds().toString() : juce::String ("-")) + " | "
                                        + juce::String (button.getX()) + " | " + (chain->isVisible() ? chain->getBounds().toString() : juce::String ("-"));
                    if (! live) idleLayout[key] = layout;
                    else expectEquals (layout, idleLayout[key], key);
                    capture (master, "master-" + juce::String (width) + (folded ? "-strip" : "") + (live ? "-recording" : "-idle"));
                }
        }
        button.onClick(); expectEquals (opens, 2);
    }
    void checkCollab (LiveMixSettings& settings)
    {
        beginTest ("a web room's grown collab window keeps its frame and bottom buttons inside the work area");
        {
            const juce::BorderSize<int> frame (31, 8, 8, 8);   // a native title bar and borders
            const auto onScreen = [&] (juce::Rectangle<int> b, juce::Rectangle<int> work, const juce::String& what)
            {
                expect (b.getY() - frame.getTop() >= work.getY() && b.getBottom() + frame.getBottom() <= work.getBottom(), what + " " + b.toString());
            };
            // 1920x1080 at 150 %: opened centred at 440x430, the room grows to the whole height the frame leaves and moves up.
            auto grown = CollabWindow::grownBounds ({ 420, 121, 440, 430 }, { 0, 0, 1280, 672 }, frame);
            expectEquals (grown.getHeight(), 672 - 39); expectEquals (grown.getX(), 420); expectEquals (grown.getWidth(), 440);
            onScreen (grown, { 0, 0, 1280, 672 }, "1080p at 150 %");
            // 1366x768 at 125 %: shorter than the layout likes, still wholly on screen.
            grown = CollabWindow::grownBounds ({ 326, 73, 440, 430 }, { 0, 0, 1093, 576 }, frame);
            expectEquals (grown.getHeight(), 576 - 39); onScreen (grown, { 0, 0, 1093, 576 }, "768p at 125 %");
            // A tall screen: 800 px, staying where it was opened when that fits and moving up when it does not.
            expectEquals (CollabWindow::grownBounds ({ 740, 100, 440, 430 }, { 0, 0, 1920, 1040 }, frame).toString(), juce::Rectangle<int> (740, 100, 440, 800).toString());
            expectEquals (CollabWindow::grownBounds ({ 740, 300, 440, 430 }, { 0, 0, 1920, 1040 }, frame).toString(), juce::Rectangle<int> (740, 232, 440, 800).toString());
            // A second monitor above the first keeps its own coordinates.
            grown = CollabWindow::grownBounds ({ 300, -900, 440, 430 }, { 0, -1050, 1680, 1010 }, frame);
            onScreen (grown, { 0, -1050, 1680, 1010 }, "second monitor");
        }
        beginTest ("three people map by slot and participant ID; each volume, invite, request and kick uses its command");
        int invites = 0; c::ParticipantId volumeId = 0, kicked = 0; float gain = -1, monitorGain = -1; bool monitorOn = true;
        juce::String accepted, rejected;
        CollabPanel::Actions actions;
        actions.personMonitorVolume = [&] (auto id, float value) { volumeId = id; gain = value; };
        actions.createWebInvite = [&] { ++invites; };
        actions.acceptWebRequest = [&] (const auto& id) { accepted = id; };
        actions.rejectWebRequest = [&] (const auto& id) { rejected = id; };
        actions.kickWebGuest = [&] (auto id) { kicked = id; };
        actions.monitor = [&] (float v, bool on) { monitorGain = v; monitorOn = on; };
        actions.outputs = [] { return CollabPanel::OutputPairs { { "1", "2", "3", "4" }, true, true, true, 4 }; };
        CollabPanel panel (settings, actions); panel.setSize (440, 800);
        auto s = room (false); panel.setSnapshot (s);
        capture (panel, "collab-host-waiting");
        const auto clipboard = juce::SystemClipboard::getTextFromClipboard();
        // A read straight after a copy comes back empty on this PC (the clipboard is busy for a moment after each
        // change; 2026-11-17: 59 of 60 reads at once, none failed 2 ms later): copy, wait, read; copy again if needed.
        juce::String copied;
        for (int attempt = 0; attempt < 20 && copied != s.webInviteUrl; ++attempt)
        {
            control<juce::TextButton> (panel, "copy-invite").onClick();
            juce::Thread::sleep (25);
            copied = juce::SystemClipboard::getTextFromClipboard();
        }
        expectEquals (copied, s.webInviteUrl);
        juce::SystemClipboard::copyTextToClipboard (clipboard);
        expect (control<juce::Label> (panel, "invite-url").getText().endsWith (ko ("…")));
        // Like the approved mock: the field shows the address without its scheme; the copy above is the full URL.
        expect (control<juce::Label> (panel, "invite-url").getText().startsWith ("dnakrhs2-crypto.github.io/"));
        control<juce::TextButton> (panel, "renew-invite").onClick(); expectEquals (invites, 1);
        s.nativeAvailable = false; panel.setSnapshot (s); expect (panel.findChildWithID ("copy-invite")->isVisible());
        s.webRequestCount = 1; s.webRequests[0] = { "request-a", ko ("하늘"), 0, true, true };
        panel.setSnapshot (s); capture (panel, "collab-request");
        expect (! panel.findChildWithID ("copy-invite")->isVisible());
        auto& viewport = control<juce::Viewport> (panel, "web-requests");
        auto* request = viewport.getViewedComponent()->getChildComponent (0);
        control<juce::TextButton> (*request, "accept").onClick(); expectEquals (accepted, juce::String ("request-a"));
        control<juce::TextButton> (*request, "reject").onClick(); expectEquals (rejected, juce::String ("request-a"));
        s.webRequests[0].canAccept = false; panel.setSnapshot (s);
        expect (! control<juce::TextButton> (*request, "accept").isEnabled());
        s.webRequestCount = 8;
        for (size_t i = 0; i < 8; ++i) s.webRequests[i] = { "request-" + juce::String ((int) i), juce::String::repeatedString (ko ("긴이름"), 12), 0, true, true };
        panel.setSize (400, 640); panel.setSnapshot (s); capture (panel, "collab-requests-long");
        expect (viewport.getVerticalScrollBar().isVisible());
        viewport.setViewPosition (0, viewport.getViewedComponent()->getHeight());
        auto* last = viewport.getViewedComponent()->getChildComponent (7);
        control<juce::TextButton> (*last, "accept").onClick(); expectEquals (accepted, juce::String ("request-7"));
        panel.setSize (440, 800); s = room(); panel.setSnapshot (s); panel.pushMeter ({ 0.3f, 0.2f }, false);
        capture (panel, "collab-host-three");
        expectEquals (control<juce::Label> (panel, "peer-nick").getText(), ko ("윤슬"));
        expectEquals (control<juce::Label> (panel, "peer-nick-2").getText(), ko ("하늘"));
        expect (! panel.findChildWithID ("volume-caption")->isVisible());
        expect (! panel.findChildWithID ("copy-invite")->isVisible());
        control<juce::Slider> (panel, "volume").setValue (37, juce::sendNotificationSync);
        expectEquals (volumeId, (c::ParticipantId) 22); expectWithinAbsoluteError (gain, 0.37f, 0.0001f);
        control<juce::Slider> (panel, "volume-2").setValue (62, juce::sendNotificationSync);
        expectEquals (volumeId, (c::ParticipantId) 33); expectWithinAbsoluteError (gain, 0.62f, 0.0001f);
        control<LampButton> (panel, "headphones").onClick(); expect (! monitorOn); expectEquals (monitorGain, 1.0f);
        control<juce::TextButton> (panel, "kick-2").onClick(); expectEquals (kicked, (c::ParticipantId) 33);
        s.route = collab::CollabAudio::Route::obs; panel.setSnapshot (s);
        for (const auto* id : { "volume", "volume-2", "headphones" }) expect (! panel.findChildWithID (id)->isEnabled());
        capture (panel, "collab-obs");
        s.route = collab::CollabAudio::Route::master; s.isHost = false; s.timeLimit.canEdit = false; s.kickableWebId = 0; s.people[2].nickname = ko ("하람");
        s.people[0].estimatedOneWayMs = 61; panel.setSnapshot (s); capture (panel, "collab-participant");
        expect (! panel.findChildWithID ("kick-2")->isVisible() && ! panel.findChildWithID ("invite-caption")->isVisible());
        s.people[2].nickname = s.people[0].nickname = juce::String::repeatedString (ko ("긴닉네임"), 10);
        panel.setSize (400, 640); panel.setSnapshot (s); capture (panel, "collab-long-names");
        expect (control<juce::Label> (panel, "peer-nick-2").getText().endsWith (ko ("…")));
        s.people[2] = {}; s.personCount = 2; s.people[0].monitorVolume = 0.62f; panel.setSnapshot (s);
        expect (! panel.findChildWithID ("volume")->isVisible() && panel.findChildWithID ("volume-2")->isVisible());
        expectEquals ((int) control<juce::Slider> (panel, "volume-2").getValue(), 62);
        expectEquals (control<juce::Label> (panel, "seat-2").getText(), ko ("자리 2"));
        capture (panel, "collab-seat-two-remains");
        s = room(); s.roomMode = c::RoomMode::legacy2; s.people[0] = s.people[2]; s.people[2] = {}; s.personCount = 2;
        s.kickableWebId = 0; panel.setSize (440, 430); panel.setSnapshot (s); capture (panel, "collab-legacy-two");
        expect (panel.findChildWithID ("volume")->isVisible() && ! panel.findChildWithID ("volume-2")->isVisible());
        control<juce::Slider> (panel, "volume").setValue (44, juce::sendNotificationSync); expectEquals (volumeId, (c::ParticipantId) 22);
        // 시간제한 in the room's real sizes (v2 rooms grow to 640..800): counting in a room of three, its last ten seconds,
        // the editor at the narrow width, a guest's view, set while waiting alone, and a call of two with the invite card
        // at 1080p 150 % (633) that keeps 방 닫기 in view
        {
            using LimitState = collab::CollabSession::Snapshot::TimeLimit::State;
            s = room(); s.timeLimit.state = LimitState::running; s.timeLimit.totalSeconds = 1800; s.timeLimit.remainingMs = 1499001;
            panel.setSize (440, 800); panel.setSnapshot (s); capture (panel, "collab-limit-three");
            expectEquals (control<juce::Label> (panel, "limit-value").getText(), juce::String ("25:00"));
            expect (panel.findChildWithID ("limit-clear")->isVisible());
            s.timeLimit.remainingMs = 7200; panel.setSize (400, 640); panel.setSnapshot (s); capture (panel, "collab-limit-three-last");
            expectEquals (control<juce::Label> (panel, "limit-value").getText(), juce::String ("00:08"));
            auto editing = room(); panel.setSnapshot (editing);
            control<juce::TextButton> (panel, "limit-add").onClick(); capture (panel, "collab-limit-three-edit-400");
            control<juce::TextButton> (panel, "limit-cancel").onClick();
            s.isHost = false; s.timeLimit.canEdit = false; s.kickableWebId = 0; s.people[2].nickname = ko ("하람");
            panel.setSize (440, 800); panel.setSnapshot (s); capture (panel, "collab-limit-three-guest");
            expect (! panel.findChildWithID ("limit-clear")->isVisible() && ! panel.findChildWithID ("limit-add")->isVisible());
            s = room (false); s.timeLimit.state = LimitState::armed; s.timeLimit.totalSeconds = 300; s.timeLimit.remainingMs = 300000;
            panel.setSnapshot (s); capture (panel, "collab-limit-waiting");
            expectEquals (control<juce::Label> (panel, "limit-value").getText(), juce::String ("05:00"));
            s = room (false); s.state = State::connected; s.personCount = 2; s.people[1] = room().people[2];   // 하람 + 윤슬, the web seat free
            CollabViewport view (settings, actions);
            view.setVisible (true);
            auto& inner = *dynamic_cast<CollabPanel*> (view.getViewedComponent());
            // 1080p 150 % (633) keeps the roomy layout; 768p 125 % (537) the compact one, whose countdown and editor stay
            // in the [시간제한 추가] row's 36 px
            for (int height : { 633, 537 })
                for (auto state : { LimitState::none, LimitState::armed, LimitState::running })
                {
                    s.timeLimit.state = state; s.timeLimit.totalSeconds = state == LimitState::none ? 0 : 600;
                    s.timeLimit.remainingMs = state == LimitState::none ? 0 : 421000;
                    view.setSize (440, height); view.setSnapshot (s); view.setViewPosition (0, 0);
                    const auto tag = "collab-limit-two-invite-" + juce::String (height)
                                   + (state == LimitState::none ? "" : state == LimitState::armed ? "-armed" : "-running");
                    capture (view, tag);
                    expect (inner.findChildWithID ("invite-caption")->isVisible(), tag);
                    expect (inner.findChildWithID (state == LimitState::none ? "limit-add" : "limit-value")->isVisible(), tag);
                    expect (! view.getVerticalScrollBar().isVisible(), tag + ": a call of two with the invite fits");
                    expectEquals (inner.getHeight(), height, tag);
                    expect (inner.findChildWithID ("leave")->getBottom() <= height - 6, tag);
                    if (state != LimitState::none)
                        expectEquals (inner.findChildWithID ("limit-clear")->getHeight(), height == 537 ? 28 : 36, tag);
                }
            s.timeLimit = {}; s.timeLimit.canEdit = true; view.setSnapshot (s);
            control<juce::TextButton> (inner, "limit-add").onClick();
            capture (view, "collab-limit-two-invite-537-edit");
            expect (! view.getVerticalScrollBar().isVisible());
            for (auto* id : { "limit-minutes", "limit-seconds", "limit-set", "limit-cancel" })
                expectEquals (inner.findChildWithID (id)->getHeight(), 28, id);
            control<juce::TextButton> (inner, "limit-cancel").onClick();
        }
    }
    void checkShortCollab (LiveMixSettings& settings)
    {
        CollabPanel::Actions actions;
        actions.outputs = [] { return CollabPanel::OutputPairs { { "1", "2", "3", "4" }, true, true, true, 4 }; };
        auto waiting = room (false);
        auto call = waiting;
        call.state = State::connected; call.personCount = 2; call.people[1] = room().people[2];
        auto request = call;
        request.webRequestCount = 1; request.webRequests[0] = { "request-a", ko ("하늘"), 0, true, true };
        const collab::CollabSession::Snapshot snapshots[] { waiting, call, request };
        const char* names[] { "waiting-invite", "call-invite", "call-request" };
        // 440x800 layout of a host, who has the 시간제한 row on top ([시간제한 추가] 36 + 12): button coordinates; the total
        // height adds 36 and the 16 px bottom margin. Lower than that total, the row's fallback takes the compact layout,
        // whose buttons end at compactBottom; its bottom margin gives up to 10 px before the window scrolls.
        const int buttonY[] { 494, 542, 485 };
        const int compactBottom[] { 488, 524, 479 };
        CollabViewport viewport (settings, actions);
        viewport.setVisible (true); // hit testing only; no native window or desktop peer
        auto& panel = *dynamic_cast<CollabPanel*> (viewport.getViewedComponent());
        beginTest ("the scrolling wrapper adds no Tab stop between the room code and the nickname");
        expect (! viewport.getWantsKeyboardFocus());
        expect (! viewport.getVerticalScrollBar().getWantsKeyboardFocus());
        for (int state = 0; state < 3; ++state)
        {
            beginTest (juce::String ("short collab window keeps controls reachable: ") + names[state]);
            CollabPanel reference (settings, actions);
            reference.setSize (440, 800); reference.setSnapshot (snapshots[state]);
            viewport.setSize (440, 800); viewport.setSnapshot (snapshots[state]);
            auto& leave = control<juce::TextButton> (panel, "leave");
            expectEquals (leave.getY(), buttonY[state]);
            for (int height : { 441, 513, 537, 800 })
            {
                const auto tag = juce::String ("collab-low-") + names[state] + "-" + juce::String (height);
                viewport.setSize (440, height);
                viewport.setViewPosition (0, 0);
                const int roomy = buttonY[state] + 36 + 16;
                const int natural = height < roomy ? compactBottom[state] + juce::jlimit (6, 16, height - compactBottom[state]) : roomy;
                const bool scrolls = height < natural;
                expectEquals (panel.getHeight(), juce::jmax (height, natural), tag);
                expect (viewport.getVerticalScrollBar().isVisible() == scrolls, tag);
                expect (! viewport.getHorizontalScrollBar().isVisible(), tag);
                expectEquals (panel.getWidth(), 440 - (scrolls ? viewport.getScrollBarThickness() : 0), tag);
                expect (viewport.getVerticalScrollBar().findColour (juce::ScrollBar::thumbColourId) == livemix::Palette::slotLine);
                layout (panel);
                capture (viewport, tag + "-top");
                std::vector<juce::Component*> buttons { &leave };
                if (state != 0) buttons.push_back (panel.findChildWithID ("rebuffer"));
                if (state < 2)
                {
                    buttons.push_back (panel.findChildWithID ("copy-invite"));
                    buttons.push_back (panel.findChildWithID ("renew-invite"));
                }
                else
                {
                    auto& requests = control<juce::Viewport> (panel, "web-requests");
                    expect (! requests.getVerticalScrollBar().isVisible());
                    auto* card = requests.getViewedComponent()->getChildComponent (0);
                    buttons.push_back (card->findChildWithID ("accept"));
                    buttons.push_back (card->findChildWithID ("reject"));
                }
                for (auto* button : buttons)
                {
                    expect (button != nullptr, tag); if (button == nullptr) continue;
                    expectEquals (button->getHeight(), 36, tag + "/" + button->getComponentID());
                    const auto bounds = panel.getLocalArea (button, button->getLocalBounds());
                    viewport.setViewPosition (0, juce::jmax (0, bounds.getBottom() - height));
                    const auto visibleBounds = viewport.getLocalArea (button, button->getLocalBounds());
                    expect (juce::Rectangle<int> (0, 0, viewport.getMaximumVisibleWidth(), height).contains (visibleBounds), tag);
                    expect (viewport.getComponentAt (visibleBounds.getCentre()) == button, tag + " reachable " + button->getComponentID());
                }
                viewport.setViewPosition (0, panel.getHeight());
                if (scrolls) capture (viewport, tag + "-bottom");
                if (height == 800)
                {
                    expectEquals (viewport.getViewPositionY(), 0);
                    for (auto* child : panel.getChildren())
                    {
                        if (! child->isVisible()) continue;
                        auto* original = reference.findChildWithID (child->getComponentID());
                        expect (original != nullptr, child->getComponentID());
                        if (original != nullptr) expect (child->getBounds() == original->getBounds(), "unchanged " + child->getComponentID());
                    }
                }
            }
        }
        beginTest ("a short collab window updates its scroll range as requests arrive and keeps the request list's own scroll");
        viewport.setSize (440, 441); viewport.setSnapshot (call);
        viewport.setViewPosition (0, panel.getHeight());
        expectEquals (panel.getHeight(), compactBottom[1] + 6);
        viewport.setSnapshot (request);
        expectEquals (panel.getHeight(), compactBottom[2] + 6);
        expect (viewport.getViewArea().contains (panel.findChildWithID ("leave")->getBounds()));
        request.webRequestCount = 8;
        for (size_t i = 0; i < 8; ++i) request.webRequests[i] = { "request-" + juce::String ((int) i), ko ("하늘"), 0, true, true };
        viewport.setSnapshot (request);
        auto& requests = control<juce::Viewport> (panel, "web-requests");
        expect (requests.getVerticalScrollBar().isVisible());
        requests.setViewPosition (0, requests.getViewedComponent()->getHeight());
        viewport.setViewPosition (0, 0);
        auto* last = requests.getViewedComponent()->getChildComponent (7)->findChildWithID ("accept");
        expectEquals (last->getHeight(), 36);
        expect (requests.getViewArea().contains (requests.getViewedComponent()->getLocalArea (last, last->getLocalBounds())));
        expect (viewport.getViewArea().contains (panel.getLocalArea (last, last->getLocalBounds())));
        capture (viewport, "collab-low-requests-last-441");
        viewport.setSnapshot (call); expectEquals (panel.getHeight(), compactBottom[1] + 6);
        viewport.setSnapshot ({});
        expectEquals (panel.getHeight(), 441); expect (! viewport.getVerticalScrollBar().isVisible());
        expectEquals (viewport.getViewPositionY(), 0);
    }
    void checkEngine (LiveMixSettings& settings, const juce::File& folder)
    {
        beginTest ("production recording window uses R8 context, writes a take and stops without closing the engine");
        MixEngine engine ("Local\\LiveMixR10Window-" + juce::Uuid().toString()); engine.prepare (48000, 120);
        recording::Options options; options.directoryUtf8 = folder.getChildFile ("engine-take").getFullPathName().toStdString();
        settings.setRecordingOptions (options);
        std::array<recording::TrackIdentity, 3> people {{ { 11, c::ParticipantKind::native, "Host" },
            { 22, c::ParticipantKind::native, "Native" }, { 33, c::ParticipantKind::web, "Web" } }};
        engine.setRecordingContext (true, people);
        settings.setMicMuteHotkey ({}); settings.setFxMuteHotkey ({}); settings.setWindowHotkey ({});
        MixDocument document (engine);
        ObsPluginActions obs;
        obs.roots = [folder] { return ObsPluginInstaller::Roots { folder, folder, folder, [] { return false; }, {} }; };
        obs.elevate = [] (juce::String&) { return ObsPluginInstaller::Result::needsElevation; };
        livemix::MainComponent main (document, settings, obs);
        MasterCard* master = nullptr;
        for (auto* child : main.getChildren()) if (auto* m = dynamic_cast<MasterCard*> (child)) master = m;
        expect (master != nullptr); if (master == nullptr) return;
        auto& open = control<RecordingButton> (*master, "recording"); open.onClick();
        RecordingWindow* opened = nullptr;
        for (int i = 0; i < juce::TopLevelWindow::getNumTopLevelWindows(); ++i)
            if (auto* w = dynamic_cast<RecordingWindow*> (juce::TopLevelWindow::getTopLevelWindow (i))) opened = w;
        expect (opened != nullptr); if (opened == nullptr) return;
        auto& window = *opened;
        expect (window.isUsingNativeTitleBar()); expectEquals (window.getName(), ko ("간단 레코딩"));
        auto* panel = dynamic_cast<RecordingPanel*> (window.getContentComponent()); expect (panel != nullptr);
        if (panel == nullptr) return;
        open.onClick(); expect (window.getContentComponent() == panel);
        // This suite runs on the harness's invisible Win32 desktop. Captures themselves remain offscreen.
        window.open(); expect (window.isVisible());
        control<RecordingButton> (*panel, "record").onClick();
        const auto wait = [&] (recording::State target)
        {
            const auto end = juce::Time::getMillisecondCounterHiRes() + 5000;
            while (engine.getRecorder().snapshot().state != target && juce::Time::getMillisecondCounterHiRes() < end)
                std::this_thread::sleep_for (std::chrono::milliseconds (10));
            return engine.getRecorder().snapshot().state == target;
        };
        expect (wait (recording::State::recording));
        auto live = engine.getRecorder().snapshot(); expect (live.collabAtStart); expectEquals ((int) live.fileCount, 4);
        expect (juce::String (live.files[0].pathUtf8).contains ("A_Host"));
        panel->setSnapshot (live); expect (! window.isVisible());
        window.open(); expect (window.isVisible());
        expect (! panel->findChildWithID ("format-wav")->isEnabled());
        window.closeButtonPressed(); expect (! window.isVisible());
        expect (engine.getRecorder().snapshot().state == recording::State::recording);
        juce::AudioBuffer<float> audio (2, 120); audio.clear();
        for (int i = 0; i < 10; ++i) engine.renderBlock (nullptr, 0, audio.getArrayOfWritePointers(), 2, 120);
        panel->setSnapshot (engine.getRecorder().snapshot());
        control<RecordingButton> (*panel, "record").onClick(); expect (wait (recording::State::idle));
        expect (juce::File (juce::String (live.files[0].pathUtf8)).getSize() > 44);
        panel->setSnapshot (engine.getRecorder().snapshot()); expect (panel->findChildWithID ("format-wav")->isEnabled());
        engine.shutdown();
    }
};
static LiveMixRecordingWindowTests liveMixRecordingWindowTests;
}
