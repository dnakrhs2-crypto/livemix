#pragma once

#include "MixModel.h"
#include "Localisation.h"
#include "recording/RecordingTypes.h"

#include <juce_data_structures/juce_data_structures.h>

#include <memory>
#include <optional>

namespace gocue::livemix
{

/** Per-user settings (%APPDATA%\LiveMix\LiveMix.settings): device state, plugin list, last session, window, tray,
    backup target. */
class LiveMixSettings
{
public:
    /** An empty directory uses the normal per-user location; tests can use an isolated directory. */
    explicit LiveMixSettings (const juce::File& directory = {});

    std::optional<MixDevice> getLastDevice() const;
    void setLastDevice (const MixDevice& device);
    std::unique_ptr<juce::XmlElement> getPluginList() const;
    void setPluginList (const juce::XmlElement* xml);
    juce::String getBundledPluginsStamp() const;
    void setBundledPluginsStamp (const juce::String& stamp);
    juce::File getSettingsDirectory() const;

    juce::File getLastSessionFile() const;
    void setLastSessionFile (const juce::File& file);
    juce::StringArray getRecentSessions() const;
    void addRecentSession (const juce::File& file);

    juce::String getWindowState() const;
    void setWindowState (const juce::String& state);

    bool getMinimiseToTray() const;
    void setMinimiseToTray (bool on);
    bool getCloseToTray() const;
    void setCloseToTray (bool on);
    /** Ask on the close button whether to quit or go to the tray (default true). When false, the close button uses
        getCloseToTray() silently. */
    bool getCloseAsk() const;
    void setCloseAsk (bool on);
    bool getStartWithWindows() const;
    void setStartWithWindows (bool on);
    /** A mic that is OFF skips its plugins (see MixEngine::setSkipChainWhenOff). */
    bool getSkipPluginsWhenOff() const;
    void setSkipPluginsWhenOff (bool on);
    bool getSendTransport() const;
    void setSendTransport (bool on);
    /** The top bar's '모니터링 끄기' switch is offered (off unless the operator turned it on in the settings). */
    bool getMonitorOffButton() const;
    void setMonitorOffButton (bool on);
    /** The monitor (the main output pair) is silent while OBS and the collab partners still get the master. In effect
        only while getMonitorOffButton() is on: a switch nobody can see never keeps the monitor silent. */
    bool getMonitorOff() const;
    void setMonitorOff (bool on);
    /** '채널 추가 버튼 잠금': the main window's '+ 마이크 채널 추가' and '+ 억스 채널 추가' cannot be pressed (off by default). */
    bool getChannelAddLock() const;
    void setChannelAddLock (bool on);

    /** Local Stream Deck / external control is opt-in. Only this preference is persisted. */
    bool getExternalControlEnabled() const;
    void setExternalControlEnabled (bool on);

    juce::String getCollabNick() const;
    void setCollabNick (const juce::String& nick);
    int getCollabPort() const;
    void setCollabPort (int port);
    int getCollabRate() const;
    void setCollabRate (int rate);
    int getCollabTimeLimitSeconds() const;
    void setCollabTimeLimitSeconds (int seconds);
    float getCollabMonitorVolume() const;
    void setCollabMonitorVolume (float volume01);
    bool getCollabMonitorOn() const;
    void setCollabMonitorOn (bool on);
    int getCollabRoute() const;          // the partner's output: 0 master, 1 direct pair, 2 heard in OBS
    void setCollabRoute (int route);
    int getCollabRouteFirst() const;     // first channel of the partner's direct pair (0 = 1-2)
    void setCollabRouteFirst (int first);
    juce::String getCollabInstallId();   // created and saved on first use
    float getCollabPersonVolume (const juce::String& nickname) const;
    void setCollabPersonVolume (const juce::String& nickname, float volume01); // most recent last, at most 32
    recording::Options getRecordingOptions() const;
    bool getStudioCollabRaw() const;
    void setStudioCollabRaw (bool);
    /** 녹음 모니터: the left channel (0-based) of the output pair the 레코딩 window's regions play on, -1 = 기본. */
    int getStudioPlaybackOutput() const;
    void setStudioPlaybackOutput (int first);
    juce::String getStudioSessionDirectory() const;
    void setStudioSessionDirectory (const juce::String&);
    juce::String getStudioImportDirectory() const;
    void setStudioImportDirectory (const juce::String&);
    bool getStudioReturnToStart() const;
    void setStudioReturnToStart (bool);
    void setRecordingOptions (const recording::Options&);

    /** The global hotkeys as KeyPress descriptions ("F9", "ctrl + alt + M"); empty = none. */
    juce::String getMicMuteHotkey() const;
    void setMicMuteHotkey (const juce::String& description);
    juce::String getFxMuteHotkey() const;
    void setFxMuteHotkey (const juce::String& description);
    juce::String getWindowHotkey() const;
    void setWindowHotkey (const juce::String& description);
    /** Every mic / every FX muted at once (the top bar's 마이크 뮤트 / FX 뮤트). */
    juce::String getMicAllMuteHotkey() const;
    void setMicAllMuteHotkey (const juce::String& description);
    juce::String getFxAllMuteHotkey() const;
    void setFxAllMuteHotkey (const juce::String& description);
    /** 레코딩 녹음 시작: local to the recording window. Defaults to R until explicitly set or cleared. */
    juce::String getStudioRecordHotkey() const;
    void setStudioRecordHotkey (const juce::String& description);
    /** The hotkey of plugin group 'group' (1..MixSession::maxPluginGroups): it switches that numbered group off and
        on across every mic channel that has one. */
    juce::String getPluginGroupHotkey (int group) const;
    void setPluginGroupHotkey (int group, const juce::String& description);
    juce::String getMasterPluginGroupHotkey (int group) const;
    void setMasterPluginGroupHotkey (int group, const juce::String& description);
    /** The hotkey that opens / closes the plugin windows of plugin group 'group' (1..MixSession::maxPluginGroups):
        the editors of that numbered group's members on every mic channel that has one. */
    juce::String getPluginGroupWindowHotkey (int group) const;
    void setPluginGroupWindowHotkey (int group, const juce::String& description);
    /** The ON/OFF hotkey of mic 'number' (1..MixSession::maxChannels) / FX 'number' (1..maxFx): it switches the
        track at that number in whichever session is open (see TrackHotkeys). */
    juce::String getMicOnHotkey (int number) const;
    void setMicOnHotkey (int number, const juce::String& description);
    juce::String getFxOnHotkey (int number) const;
    void setFxOnHotkey (int number, const juce::String& description);
    juce::String getAuxOnHotkey (int number) const;
    void setAuxOnHotkey (int number, const juce::String& description);

    /** The notice about a plugin with latency in a mic chain: closed once by the operator, never shown again. */
    bool getLatencyNoticeDismissed() const;
    void setLatencyNoticeDismissed (bool dismissed);

    /** VST2 plugins offered and used (off unless the operator switched it on). */
    bool getVst2Enabled() const;
    void setVst2Enabled (bool on);
    /** The plugins switched off in the manager (PluginHost::keyFor keys). */
    juce::StringArray getDisabledPlugins() const;
    void setDisabledPlugins (const juce::StringArray& keys);

    /** The LUFS meter's target (-14 unless chosen: YouTube / Spotify) and whether its window stays over the others. */
    double getLufsTarget() const;
    void setLufsTarget (double lufs);
    bool getLufsAlwaysOnTop() const;
    void setLufsAlwaysOnTop (bool on);

    juce::String getBackupUrl() const;       // WebDAV base, e.g. https://parkdoomin.synology.me:5006
    void setBackupUrl (const juce::String& url);
    juce::String getBackupFolder() const;    // e.g. /LiveMix 백업
    void setBackupFolder (const juce::String& folder);
    juce::String getBackupUser() const;
    void setBackupUser (const juce::String& user);
    juce::String getBackupCreator() const;   // the last creator name typed
    void setBackupCreator (const juce::String& name);
    bool getBackupRememberPassword() const;
    void setBackupRememberPassword (bool on);
    /** The password lives in the Windows credential store, never in the settings file. */
    juce::String getBackupPassword() const;
    void setBackupPassword (const juce::String& password);

    juce::String getLanguage() const;
    void setLanguage (Language language);
    Language resolveLanguage (unsigned displayLanguage, const juce::String& environment);

    juce::String getLastRunVersion() const;
    void setLastRunVersion (const juce::String& version);

    void saveIfNeeded();

private:
    juce::ApplicationProperties properties;
    juce::PropertiesFile* settings = nullptr;
};

} // namespace gocue::livemix
