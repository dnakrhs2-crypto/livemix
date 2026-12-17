#pragma once

#include "../MixModel.h"
#include "StudioEngine.h"
#include "StudioExport.h"
#include "StudioModel.h"

#include <functional>
#include <memory>

namespace gocue::livemix
{
class MixDocument;
class LiveMixSettings;
}

namespace gocue::livemix::studio
{

/** The 레코딩 window's state and commands, message thread only: the session and its file, the selection, the
    clipboard, undo, the transport and the LiveMix mic channels it follows. The window draws from it and calls it;
    it never shows a dialog itself (the window asks about saving, picks files and folders).

    Transport (Pro Tools like): Space = play / stop from the playhead (stops a recording too); after playing, the
    playhead stays at the chosen start or stop position; after a take, it goes to the take's end (the next take follows on,
    it never records over the last one by accident). */
class StudioController
{
public:
    StudioController (StudioEngine&, MixDocument&, LiveMixSettings&);
    ~StudioController();

    const Session& getSession() const noexcept;
    const Selection& getSelection() const noexcept;
    /** The selector: a range on some tracks, or a click (an insertion point: start == end), which also moves the
        playhead there. */
    void setSelection (const Selection&);
    Frames getPlayhead() const noexcept;      // the transport position while playing, the edit cursor otherwise
    void setPlayhead (Frames);                // a click on the ruler / an empty part of a track (stopped only)
    /** Move the insertion point, continuing playback with a new stop origin. Refused during a take or its finalisation. */
    bool locate (Frames at);

    // Markers are independent of audio. Each change is one undo step, even during playback or recording.
    juce::Uuid addMarker (Frames at, const juce::String& name = {});
    juce::Uuid addMarkerAtPlayhead();
    bool renameMarker (const juce::Uuid&, const juce::String& name);
    bool moveMarker (const juce::Uuid&, Frames at);
    bool removeMarker (const juce::Uuid&);
    juce::String getMarkerTimeline() const;
    juce::Result writeMarkerTimeline (const juce::File&) const;
    juce::File getMarkerTimelineFile() const;

    //==============================================================================
    // 세션 menu (the window asks to save a dirty session first, and picks the files)
    juce::File getFile() const;               // the session file, or juce::File() for a new one never saved
    juce::File getOpenedFile() const;         // the actual backup while viewing one, otherwise getFile()
    bool hasFile() const noexcept;
    /** The window title's name: the file name without '.lmrec', or 새 세션. */
    juce::String getDisplayName() const;
    bool isDirty() const noexcept;
    /** Opened from an automatic backup and not saved since. Its file is the original session file, which only 저장
        writes (Ctrl+S, or 저장 when closing asks): looking at an older backup leaves the session as it was. */
    bool isFromBackup() const noexcept;
    void newSession();                         // clears the hidden window's session after discarding
    /** The Windows folder picker opens in the last session's parent, or at the simple recording location. */
    juce::File getSessionChooserDirectory() const;
    /** Opens the newest direct .lmrec (openExisting), or creates a file-backed session in an empty or a new dated
        folder. 새로 만들기 (gom 2026-12-10) always creates. */
    juce::Result useFolder (const juce::File&, bool openExisting = true);
    /** The folder 불러오기 opens in: the last session's own folder, else as getSessionChooserDirectory(). */
    juce::File getLastSessionDirectory() const;
    juce::Result open (const juce::File& sessionFile);
    juce::Result save();                       // needs hasFile()
    juce::Result saveAs (const juce::File& sessionFile);
    /** Where a new session's takes go until it is saved: '<간단 레코딩 저장 위치>/레코딩_<yyyy-MM-dd_HH-mm-ss>',
        made on the first take; also the folder the save-as chooser opens in. */
    juce::File getWorkingFolder() const;
    void backupIfChanged (juce::Time now);      // the visible window's three-minute timer

    //==============================================================================
    // Transport
    void togglePlay();                         // Space
    RecordingBlock recordingBlock() const;
    bool canStartRecording() const { return recordingBlock() == RecordingBlock::none; }
    /** The record button / the '레코딩 녹음 시작' hotkey: a take on the armed tracks from the playhead. "" or why not
        (also sent to onMessage). Already recording: nothing. Optional typed reason for this attempt. */
    juce::String record (RecordingBlock* blocked = nullptr);
    void stopTransport();  // user stop: release transport now, finish partner WAVs on the writer
    void stop();           // also joins and places any pending take (save, close, next take)
    bool getReturnToStart() const;             // playback stops at its origin by default
    void setReturnToStart (bool);
    bool isPlaying() const noexcept;
    bool isRecording() const noexcept;

    //==============================================================================
    // Edits: each one is one undo step, marks the session dirty and replays it to the engine.
    bool split();                              // Ctrl+E
    bool cut();                                // Ctrl+X
    bool copy();                               // Ctrl+C (no change, no undo step)
    bool paste();                              // Ctrl+V at the selection
    bool remove();                             // Delete / Backspace
    bool undo();                               // Ctrl+Z
    bool redo();                               // Ctrl+Shift+Z / Ctrl+Y
    bool canUndo() const noexcept;
    bool canRedo() const noexcept;

    struct InputChoice
    {
        int first;   // zero-based physical input
        bool stereo;
        juce::String label;              // same text as the channel card
        juce::StringArray channelNames;  // mixer channels assigned to either input, in mixer order
    };
    std::vector<InputChoice> getInputChoices() const;
    bool canAddInputTrack() const;
    juce::Uuid addInputTrack (int first, bool stereo);   // empty track, null UUID on refusal
    bool canDuplicateTrack (const juce::Uuid& trackId) const;
    bool canDeleteTrack (const juce::Uuid& trackId) const;
    /** Copies the track's regions on the same input, returning the new track id or a null UUID on refusal. */
    juce::Uuid duplicateTrack (const juce::Uuid& trackId);
    bool deleteTrack (const juce::Uuid& trackId);

    /** Begins a grab, trim or fade on mouse down. Returns false while recording or if a gesture is already open.
        endGesture() on mouse up adds one undo step if the drag changed the session. */
    bool beginGesture();
    void endGesture();
    bool moveClip (const juce::Uuid& clip, Frames newPosition);
    bool trimStart (const juce::Uuid& clip, Frames newStart);
    bool trimEnd (const juce::Uuid& clip, Frames newEnd);
    bool setFades (const juce::Uuid& clip, Frames fadeIn, Frames fadeOut);
    /** Saved with the track, clamped to its height limits, independent of undo/redo. */
    void setTrackHeight (const juce::Uuid& trackId, int px);

    // Audio import. The worker owns its converted files until the batch is placed in one edit.
    juce::File getImportFolder() const;
    void importAudio (juce::Array<juce::File> files);
    bool isImporting() const noexcept;
    void cancelImport();
    /** Message thread, 0..100 while converting. At -1 clear progress and retain any reported warnings. */
    std::function<void (int percent, const juce::String& warnings)> onImportProgress;

    //==============================================================================
    // Track header buttons
    bool hasRecordingInput (const Track&) const noexcept;
    void setRecArm (const juce::Uuid& trackId, bool);   // ●
    void setSolo (const juce::Uuid& trackId, bool);     // S
    void setMute (const juce::Uuid& trackId, bool);     // M
    /** I: the LiveMix mic's own ON/OFF (the live sound in the mix, the partner and OBS - exactly the channel card's
        switch); the takes record the raw input either way. */
    void toggleChannelOn (const juce::Uuid& trackId);
    bool isChannelOn (const juce::Uuid& trackId) const;

    /** Raw input peak on this side since the last read (0..1), shared by tracks using the same input. */
    float readInputLevel (const juce::Uuid& trackId, int side);

    // Message thread. Detach with nullptr before destroying a shorter-lived directory.
    void setPartnerDirectory (PartnerDirectory*);
    void syncPartners();
    PartnerTrackState getPartnerState (const juce::Uuid& trackId) const noexcept;
    bool partnerTrackLimitReached() const noexcept;
    PartnerTakeQuality getTakeQuality (const juce::Uuid& trackId) const;
    void cancelPartnerRequests();             // also before a close / quit save prompt

    //==============================================================================
    // 합방으로 보낼 소리 (remembered in the settings; applies only while the window is open)
    StudioEngine::CollabSource getCollabSource() const noexcept;
    void setCollabSource (StudioEngine::CollabSource);

    // 녹음 모니터 (gom 2026-12-10 "같은 asio 장치 내에서 아웃풋을 다른걸 고르게 하라고"): the output pair of LiveMix's own
    // device the regions play on - its left channel, 0-based - or -1 for 기본, the mic monitor's pair. Remembered on
    // this PC (not in the .lmrec); the collab send keeps the playback either way.
    int getPlaybackOutput() const;
    void setPlaybackOutput (int first);
    /** The open device's outputs as the main window's output pickers list them: an ASIO device's every output,
        a Windows render endpoint's two (unnamed: '1-2'), none without a device. */
    juce::StringArray getPlaybackOutputNames() const;
    void windowOpened();
    void windowClosed();                       // stops playing / recording first

    //==============================================================================
    // 내보내기, on a background thread: progress (0..1) and done come back on the message thread.
    bool canSoloBounce() const;
    void exportAsync (const ExportOptions&, std::function<void (double)> progress,
                      std::function<void (const ExportResult&)> done);
    bool isExporting() const noexcept;
    /** The 저장 위치 the export window starts with: the session's folder (gom 2026-12-10), or the folder an export of
        this session used instead; a session never saved: the 간단 레코딩 저장 위치. */
    juce::File getExportFolder() const;
    /** Goes up with every session started or opened, the same file again too: what was shown for the last one (an
        export's result, a folder picked for it) is not for this one. */
    int getSessionGeneration() const noexcept;

    //==============================================================================
    /** The LiveMix session's mic channels changed (added, removed, renamed, stereo): the tracks follow. */
    void syncChannels();

    /** Anything the window shows changed (the session, the selection, the transport, a track button). */
    std::function<void()> onChanged;
    /** A line for the window's status text (why a take did not start, a take interrupted, an export failed). */
    std::function<void (const juce::String&)> onMessage;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StudioController)
};

} // namespace gocue::livemix::studio
