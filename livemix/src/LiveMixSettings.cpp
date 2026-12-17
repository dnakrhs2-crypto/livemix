#include "LiveMixSettings.h"
#include "CollabProtocol.h"
#include "MixModel.h"

#include "WebDavBackup.h"
#include <cmath>

#if JUCE_WINDOWS
 #include <windows.h>
 #include <wincred.h>
 #pragma comment(lib, "advapi32.lib")
#endif

namespace gocue::livemix
{

namespace Keys
{
    constexpr const char* audioDeviceState = "audioDeviceState";
    constexpr const char* lastDevice = "lastDevice";
    constexpr const char* pluginList = "pluginList";
    constexpr const char* lastSession = "lastSession";
    constexpr const char* recent = "recentSessions";
    constexpr const char* windowState = "windowState";
    constexpr const char* minimiseToTray = "minimiseToTray";
    constexpr const char* closeToTray = "closeToTray";
    constexpr const char* closeAsk = "closeAsk";
    constexpr const char* startWithWindows = "startWithWindows";
    constexpr const char* skipPluginsWhenOff = "skipPluginsWhenOff";
    constexpr const char* sendTransportToPlugins = "sendTransportToPlugins";
    constexpr const char* monitorOffButton = "monitorOffButton";
    constexpr const char* monitorOff = "monitorOff";
    constexpr const char* channelAddLock = "channelAddLock";
    constexpr const char* externalControlEnabled = "externalControlEnabled";
    constexpr const char* collabNick = "collabNick";
    constexpr const char* collabPort = "collabPort";
    constexpr const char* collabRate = "collabRate";
    constexpr const char* collabTimeLimitSeconds = "collabTimeLimitSeconds";
    constexpr const char* collabMonitorVolume = "collabMonitorVolume";
    constexpr const char* collabMonitorOn = "collabMonitorOn";
    constexpr const char* collabRoute = "collabRoute";
    constexpr const char* collabRouteFirst = "collabRouteFirst";
    constexpr const char* collabInstallId = "collabInstallId";
    constexpr const char* collabPersonVolumes = "collabPersonVolumes";
    constexpr const char* backupUrl = "backupUrl";
    constexpr const char* backupFolder = "backupFolder";
    constexpr const char* backupUser = "backupUser";
    constexpr const char* backupCreator = "backupCreator";
    constexpr const char* backupRemember = "backupRememberPassword";
    constexpr const char* lastRunVersion = "lastRunVersion";
    constexpr const char* micMuteHotkey = "micMuteHotkey";
    constexpr const char* fxMuteHotkey = "fxMuteHotkey";
    constexpr const char* windowHotkey = "windowHotkey";
    constexpr const char* micAllMuteHotkey = "micAllMuteHotkey";
    constexpr const char* fxAllMuteHotkey = "fxAllMuteHotkey";
    constexpr const char* studioRecordHotkey = "studioRecordHotkey";
    constexpr const char* pluginGroupHotkey = "pluginGroupHotkey";   // + the group number (1..5)
    constexpr const char* pluginGroupWindowHotkey = "pluginGroupWindowHotkey";   // + the group number (1..5)
    constexpr const char* micOnHotkey = "micOnHotkey";               // + the mic number (1..8)
    constexpr const char* fxOnHotkey = "fxOnHotkey";                 // + the FX number (1..4)
    constexpr const char* auxOnHotkey = "auxOnHotkey";               // + the aux number (1..4)
    constexpr const char* vst2Enabled = "vst2Enabled";
    constexpr const char* disabledPlugins = "disabledPlugins";
    constexpr const char* lufsTarget = "lufsTarget";
    constexpr const char* lufsAlwaysOnTop = "lufsAlwaysOnTop";
    constexpr const char* latencyNoticeDismissed = "latencyNoticeDismissed";
}

LiveMixSettings::LiveMixSettings (const juce::File& directory)
{
    // 시험 전용: headless executable tests use the same directory injection as in-process tests.
    const auto testDirectory = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_SETTINGS_DIR", {});
    const auto settingsDirectory = directory != juce::File() ? directory
        : testDirectory.isNotEmpty() ? juce::File (testDirectory) : juce::File();
    juce::PropertiesFile::Options options;
    options.applicationName = "LiveMix";
    options.filenameSuffix = "settings";
    options.folderName = settingsDirectory == juce::File() ? juce::String ("LiveMix") : settingsDirectory.getFullPathName();
    options.osxLibrarySubFolder = "Application Support";
    options.commonToAllUsers = false;
    options.storageFormat = juce::PropertiesFile::storeAsXML;
    options.millisecondsBeforeSaving = 1000;
    properties.setStorageParameters (options);
    settings = properties.getUserSettings();

    if (! settings->containsKey (Keys::lastDevice))
        if (auto xml = settings->getXmlValue (Keys::audioDeviceState); xml != nullptr && xml->hasTagName ("DEVICESETUP"))
        {
            MixDevice device;
            device.input = xml->getStringAttribute ("audioDeviceName");
            if (device.input.isEmpty()) device.input = xml->getStringAttribute ("audioInputDeviceName");
            if (device.input.isEmpty()) device.input = xml->getStringAttribute ("audioOutputDeviceName");
            device.output = device.input;
            device.bufferSize = xml->getIntAttribute ("audioDeviceBufferSize", 256);
            device.sampleRate = xml->getDoubleAttribute ("audioDeviceRate", 48000.0);
            if (device.input.isNotEmpty()) setLastDevice (device);
        }
}

std::optional<MixDevice> LiveMixSettings::getLastDevice() const
{
    const auto value = juce::JSON::parse (settings->getValue (Keys::lastDevice));
    if (value.getDynamicObject() == nullptr) return std::nullopt;
    MixDevice device;
    device.type = value.getProperty ("type", "ASIO").toString();
    device.input = value.getProperty ("input", "").toString();
    device.output = value.getProperty ("output", "").toString();
    device.bufferSize = (int) value.getProperty ("bufferSize", 256);
    device.sampleRate = (double) value.getProperty ("sampleRate", 48000.0);
    device.sampleFormat = MixDevice::readSampleFormat (value.getProperty ("sampleFormat", {}));
    if (device.isAsio()) device.output = device.input;
    return device.input.isEmpty() ? std::nullopt : std::optional<MixDevice> (device);
}

void LiveMixSettings::setLastDevice (const MixDevice& device)
{
    auto value = std::make_unique<juce::DynamicObject>();
    value->setProperty ("type", device.type);
    value->setProperty ("input", device.input);
    value->setProperty ("output", device.isAsio() ? device.input : device.output);
    value->setProperty ("bufferSize", device.bufferSize);
    value->setProperty ("sampleRate", device.sampleRate);
    value->setProperty ("sampleFormat", device.sampleFormat);
    settings->setValue (Keys::lastDevice, juce::JSON::toString (juce::var (value.release()), true));
}

std::unique_ptr<juce::XmlElement> LiveMixSettings::getPluginList() const { return settings->getXmlValue (Keys::pluginList); }
juce::String LiveMixSettings::getBundledPluginsStamp() const { return settings->getValue ("bundledPluginsStamp"); }
void LiveMixSettings::setBundledPluginsStamp (const juce::String& stamp) { settings->setValue ("bundledPluginsStamp", stamp); }
juce::File LiveMixSettings::getSettingsDirectory() const { return settings->getFile().getParentDirectory(); }
void LiveMixSettings::setPluginList (const juce::XmlElement* xml)
{
    if (xml != nullptr) settings->setValue (Keys::pluginList, xml); else settings->removeValue (Keys::pluginList);
}

juce::File LiveMixSettings::getLastSessionFile() const
{
    const auto path = settings->getValue (Keys::lastSession);
    return path.isNotEmpty() ? juce::File (path) : juce::File();
}

void LiveMixSettings::setLastSessionFile (const juce::File& file)
{
    settings->setValue (Keys::lastSession, file == juce::File() ? juce::String() : file.getFullPathName());
}

juce::StringArray LiveMixSettings::getRecentSessions() const
{
    juce::StringArray list;
    list.addLines (settings->getValue (Keys::recent));
    list.removeEmptyStrings();
    return list;
}

void LiveMixSettings::addRecentSession (const juce::File& file)
{
    auto list = getRecentSessions();
    list.removeString (file.getFullPathName());
    list.insert (0, file.getFullPathName());

    while (list.size() > 10)
        list.remove (list.size() - 1);

    settings->setValue (Keys::recent, list.joinIntoString ("\n"));
}

juce::String LiveMixSettings::getWindowState() const { return settings->getValue (Keys::windowState); }
void LiveMixSettings::setWindowState (const juce::String& state) { settings->setValue (Keys::windowState, state); }

bool LiveMixSettings::getMinimiseToTray() const { return settings->getBoolValue (Keys::minimiseToTray, true); }
void LiveMixSettings::setMinimiseToTray (bool on) { settings->setValue (Keys::minimiseToTray, on); }
bool LiveMixSettings::getCloseToTray() const { return settings->getBoolValue (Keys::closeToTray, true); }
void LiveMixSettings::setCloseToTray (bool on) { settings->setValue (Keys::closeToTray, on); }
bool LiveMixSettings::getCloseAsk() const { return settings->getBoolValue (Keys::closeAsk, true); }
void LiveMixSettings::setCloseAsk (bool on) { settings->setValue (Keys::closeAsk, on); }
bool LiveMixSettings::getStartWithWindows() const { return settings->getBoolValue (Keys::startWithWindows, false); }
void LiveMixSettings::setStartWithWindows (bool on) { settings->setValue (Keys::startWithWindows, on); }
bool LiveMixSettings::getSkipPluginsWhenOff() const { return settings->getBoolValue (Keys::skipPluginsWhenOff, true); }
void LiveMixSettings::setSkipPluginsWhenOff (bool on) { settings->setValue (Keys::skipPluginsWhenOff, on); }
bool LiveMixSettings::getSendTransport() const { return settings->getBoolValue (Keys::sendTransportToPlugins, true); }
void LiveMixSettings::setSendTransport (bool on) { settings->setValue (Keys::sendTransportToPlugins, on); }
bool LiveMixSettings::getMonitorOffButton() const { return settings->getBoolValue (Keys::monitorOffButton, false); }
void LiveMixSettings::setMonitorOffButton (bool on) { settings->setValue (Keys::monitorOffButton, on); }
bool LiveMixSettings::getMonitorOff() const { return settings->getBoolValue (Keys::monitorOff, false); }
void LiveMixSettings::setMonitorOff (bool on) { settings->setValue (Keys::monitorOff, on); }
bool LiveMixSettings::getChannelAddLock() const { return settings->getBoolValue (Keys::channelAddLock, false); }
void LiveMixSettings::setChannelAddLock (bool on) { settings->setValue (Keys::channelAddLock, on); }

bool LiveMixSettings::getExternalControlEnabled() const { return settings->getBoolValue (Keys::externalControlEnabled, false); }
void LiveMixSettings::setExternalControlEnabled (bool on) { settings->setValue (Keys::externalControlEnabled, on); }

juce::String LiveMixSettings::getCollabNick() const { return settings->getValue (Keys::collabNick); }
void LiveMixSettings::setCollabNick (const juce::String& nick) { settings->setValue (Keys::collabNick, nick.trim().substring (0, 40)); }
int LiveMixSettings::getCollabPort() const { return juce::jlimit (1024, 65535, settings->getIntValue (Keys::collabPort, 49731)); }
void LiveMixSettings::setCollabPort (int port) { settings->setValue (Keys::collabPort, juce::jlimit (1024, 65535, port)); }
int LiveMixSettings::getCollabRate() const
{
    const int rate = settings->getIntValue (Keys::collabRate, collab::defaultWireRate);
    return collab::isValidWireRate (rate) ? rate : collab::defaultWireRate;
}
void LiveMixSettings::setCollabRate (int rate)
{
    if (collab::isValidWireRate (rate)) settings->setValue (Keys::collabRate, rate);
}
int LiveMixSettings::getCollabTimeLimitSeconds() const
{
    return juce::jlimit (1, collab::contracts::maxTimeLimitSeconds, settings->getIntValue (Keys::collabTimeLimitSeconds, 300));
}
void LiveMixSettings::setCollabTimeLimitSeconds (int seconds)
{
    settings->setValue (Keys::collabTimeLimitSeconds, juce::jlimit (1, collab::contracts::maxTimeLimitSeconds, seconds));
}
float LiveMixSettings::getCollabMonitorVolume() const { return (float) juce::jlimit (0.0, 1.0, settings->getDoubleValue (Keys::collabMonitorVolume, 1.0)); }
void LiveMixSettings::setCollabMonitorVolume (float volume01) { settings->setValue (Keys::collabMonitorVolume, juce::jlimit (0.0f, 1.0f, volume01)); }
bool LiveMixSettings::getCollabMonitorOn() const { return settings->getBoolValue (Keys::collabMonitorOn, true); }
void LiveMixSettings::setCollabMonitorOn (bool on) { settings->setValue (Keys::collabMonitorOn, on); }
int LiveMixSettings::getCollabRoute() const
{
    const int route = settings->getIntValue (Keys::collabRoute, 0);
    return route >= 0 && route <= 2 ? route : 0;
}
void LiveMixSettings::setCollabRoute (int route) { settings->setValue (Keys::collabRoute, route >= 0 && route <= 2 ? route : 0); }
int LiveMixSettings::getCollabRouteFirst() const
{
    return juce::jlimit (0, MixSession::maxDeviceChannels - 2, settings->getIntValue (Keys::collabRouteFirst, 0));
}
void LiveMixSettings::setCollabRouteFirst (int first)
{
    settings->setValue (Keys::collabRouteFirst, juce::jlimit (0, MixSession::maxDeviceChannels - 2, first));
}
juce::String LiveMixSettings::getCollabInstallId()
{
    // made on the first room created or joined, so a LiveMix that never collabs keeps its settings file as it was
    if (settings->getValue (Keys::collabInstallId).isEmpty())
    {
        settings->setValue (Keys::collabInstallId, juce::Uuid().toString());
        saveIfNeeded();
    }
    return settings->getValue (Keys::collabInstallId);
}

float LiveMixSettings::getCollabPersonVolume (const juce::String& nickname) const
{
    const auto saved = juce::JSON::parse (settings->getValue (Keys::collabPersonVolumes));
    if (const auto* entries = saved.getArray())
        for (const auto& entry : *entries)
            if (entry["nickname"].toString() == nickname)
            {
                const auto volume = (float) entry["volume"];
                if (std::isfinite (volume)) return juce::jlimit (0.0f, 1.0f, volume);
            }
    return getCollabMonitorVolume();
}

void LiveMixSettings::setCollabPersonVolume (const juce::String& nickname, float volume)
{
    if (nickname.isEmpty()) return;
    const auto saved = juce::JSON::parse (settings->getValue (Keys::collabPersonVolumes));
    juce::Array<juce::var> entries;
    if (const auto* old = saved.getArray())
        for (const auto& entry : *old)
            if (entry["nickname"].toString() != nickname) entries.add (entry);
    while (entries.size() >= 32) entries.remove (0);
    auto* entry = new juce::DynamicObject();
    entry->setProperty ("nickname", nickname);
    entry->setProperty ("volume", juce::jlimit (0.0f, 1.0f, std::isfinite (volume) ? volume : 0.0f));
    entries.add (juce::var (entry));
    settings->setValue (Keys::collabPersonVolumes, juce::JSON::toString (entries, true));
}

bool LiveMixSettings::getStudioCollabRaw() const { return settings->getBoolValue ("studioCollabRaw", false); }
void LiveMixSettings::setStudioCollabRaw (bool raw) { settings->setValue ("studioCollabRaw", raw); }
int LiveMixSettings::getStudioPlaybackOutput() const
{
    // 0.29.0's 'another ASIO device' keys (studioPlaybackMonitorDevice / First) are not read: gom 2026-12-10 wanted an
    // output pair of the same device, so a PC that picked another device starts on 기본
    return juce::jlimit (-1, MixSession::maxDeviceChannels - 2, settings->getIntValue ("studioPlaybackOutput", -1));
}
void LiveMixSettings::setStudioPlaybackOutput (int first)
{
    settings->setValue ("studioPlaybackOutput", first < 0 ? -1 : first);
    settings->removeValue ("studioPlaybackMonitorDevice");
    settings->removeValue ("studioPlaybackMonitorFirst");
}
juce::String LiveMixSettings::getStudioSessionDirectory() const { return settings->getValue ("studioSessionDirectory"); }
void LiveMixSettings::setStudioSessionDirectory (const juce::String& path) { settings->setValue ("studioSessionDirectory", path); }
juce::String LiveMixSettings::getStudioImportDirectory() const { return settings->getValue ("studioImportDirectory"); }
void LiveMixSettings::setStudioImportDirectory (const juce::String& path) { settings->setValue ("studioImportDirectory", path); }
bool LiveMixSettings::getStudioReturnToStart() const { return settings->getBoolValue ("studioReturnToStart", true); }
void LiveMixSettings::setStudioReturnToStart (bool on) { settings->setValue ("studioReturnToStart", on); }

recording::Options LiveMixSettings::getRecordingOptions() const
{
    recording::Options result;
    result.format = settings->getValue (recording::formatSetting) == "mp3" ? recording::Format::mp3 : recording::Format::wav;
    const int kbps = settings->getIntValue (recording::bitrateSetting, 320);
    result.mp3Kbps = kbps == 128 || kbps == 256 || kbps == 320 ? (unsigned) kbps : 320;
    result.directoryUtf8 = settings->getValue (recording::directorySetting).toStdString();
    return result;
}

void LiveMixSettings::setRecordingOptions (const recording::Options& options)
{
    settings->setValue (recording::formatSetting, options.format == recording::Format::mp3 ? "mp3" : "wav");
    const auto kbps = options.mp3Kbps;
    settings->setValue (recording::bitrateSetting, (int) (kbps == 128 || kbps == 256 || kbps == 320 ? kbps : 320));
    const auto directory = juce::String::fromUTF8 (options.directoryUtf8.c_str());
    settings->setValue (recording::directorySetting, directory.isEmpty() ? juce::String() : juce::File (directory).getFullPathName());
}

juce::String LiveMixSettings::getMicMuteHotkey() const { return settings->getValue (Keys::micMuteHotkey); }
void LiveMixSettings::setMicMuteHotkey (const juce::String& description) { settings->setValue (Keys::micMuteHotkey, description.trim()); }
juce::String LiveMixSettings::getFxMuteHotkey() const { return settings->getValue (Keys::fxMuteHotkey); }
void LiveMixSettings::setFxMuteHotkey (const juce::String& description) { settings->setValue (Keys::fxMuteHotkey, description.trim()); }
juce::String LiveMixSettings::getWindowHotkey() const { return settings->getValue (Keys::windowHotkey); }
void LiveMixSettings::setWindowHotkey (const juce::String& description) { settings->setValue (Keys::windowHotkey, description.trim()); }
juce::String LiveMixSettings::getMicAllMuteHotkey() const { return settings->getValue (Keys::micAllMuteHotkey); }
void LiveMixSettings::setMicAllMuteHotkey (const juce::String& description) { settings->setValue (Keys::micAllMuteHotkey, description.trim()); }
juce::String LiveMixSettings::getFxAllMuteHotkey() const { return settings->getValue (Keys::fxAllMuteHotkey); }
void LiveMixSettings::setFxAllMuteHotkey (const juce::String& description) { settings->setValue (Keys::fxAllMuteHotkey, description.trim()); }
juce::String LiveMixSettings::getStudioRecordHotkey() const
{
    // Enter is the 레코딩 window's own key since 0.32.0 (to the start, gom 2026-12-14): one stored before records with R
    const auto stored = settings->getValue (Keys::studioRecordHotkey, "R");
    return stored.trim().equalsIgnoreCase ("return") ? juce::String ("R") : stored;
}
void LiveMixSettings::setStudioRecordHotkey (const juce::String& description) { settings->setValue (Keys::studioRecordHotkey, description.trim()); }

juce::String LiveMixSettings::getPluginGroupHotkey (int group) const
{
    return settings->getValue (juce::String (Keys::pluginGroupHotkey) + juce::String (group));
}

void LiveMixSettings::setPluginGroupHotkey (int group, const juce::String& description)
{
    settings->setValue (juce::String (Keys::pluginGroupHotkey) + juce::String (group), description.trim());
}

juce::String LiveMixSettings::getMasterPluginGroupHotkey (int group) const
{
    return settings->getValue ("masterPluginGroupHotkey" + juce::String (group));
}

void LiveMixSettings::setMasterPluginGroupHotkey (int group, const juce::String& description)
{
    settings->setValue ("masterPluginGroupHotkey" + juce::String (group), description.trim());
}

juce::String LiveMixSettings::getPluginGroupWindowHotkey (int group) const
{
    return settings->getValue (juce::String (Keys::pluginGroupWindowHotkey) + juce::String (group));
}

void LiveMixSettings::setPluginGroupWindowHotkey (int group, const juce::String& description)
{
    settings->setValue (juce::String (Keys::pluginGroupWindowHotkey) + juce::String (group), description.trim());
}

juce::String LiveMixSettings::getMicOnHotkey (int number) const
{
    return settings->getValue (juce::String (Keys::micOnHotkey) + juce::String (number));
}

void LiveMixSettings::setMicOnHotkey (int number, const juce::String& description)
{
    settings->setValue (juce::String (Keys::micOnHotkey) + juce::String (number), description.trim());
}

juce::String LiveMixSettings::getFxOnHotkey (int number) const
{
    return settings->getValue (juce::String (Keys::fxOnHotkey) + juce::String (number));
}

void LiveMixSettings::setFxOnHotkey (int number, const juce::String& description)
{
    settings->setValue (juce::String (Keys::fxOnHotkey) + juce::String (number), description.trim());
}

juce::String LiveMixSettings::getAuxOnHotkey (int number) const
{
    return settings->getValue (juce::String (Keys::auxOnHotkey) + juce::String (number));
}

void LiveMixSettings::setAuxOnHotkey (int number, const juce::String& description)
{
    settings->setValue (juce::String (Keys::auxOnHotkey) + juce::String (number), description.trim());
}

bool LiveMixSettings::getLatencyNoticeDismissed() const { return settings->getBoolValue (Keys::latencyNoticeDismissed, false); }
void LiveMixSettings::setLatencyNoticeDismissed (bool dismissed) { settings->setValue (Keys::latencyNoticeDismissed, dismissed); }

bool LiveMixSettings::getVst2Enabled() const { return settings->getBoolValue (Keys::vst2Enabled, false); }
void LiveMixSettings::setVst2Enabled (bool on) { settings->setValue (Keys::vst2Enabled, on); }

double LiveMixSettings::getLufsTarget() const { return settings->getDoubleValue (Keys::lufsTarget, -14.0); }
void LiveMixSettings::setLufsTarget (double lufs) { settings->setValue (Keys::lufsTarget, lufs); }
bool LiveMixSettings::getLufsAlwaysOnTop() const { return settings->getBoolValue (Keys::lufsAlwaysOnTop, false); }
void LiveMixSettings::setLufsAlwaysOnTop (bool on) { settings->setValue (Keys::lufsAlwaysOnTop, on); }

juce::StringArray LiveMixSettings::getDisabledPlugins() const
{
    juce::StringArray keys;
    keys.addLines (settings->getValue (Keys::disabledPlugins));
    keys.removeEmptyStrings();
    return keys;
}

void LiveMixSettings::setDisabledPlugins (const juce::StringArray& keys) { settings->setValue (Keys::disabledPlugins, keys.joinIntoString ("\n")); }

juce::String LiveMixSettings::getBackupUrl() const { return settings->getValue (Keys::backupUrl, "https://parkdoomin.synology.me:5006"); }   // the credential key's server part (the server itself is built in)
void LiveMixSettings::setBackupUrl (const juce::String& url) { settings->setValue (Keys::backupUrl, url.trim()); }
juce::String LiveMixSettings::getBackupFolder() const { return settings->getValue (Keys::backupFolder, juce::String::fromUTF8 ("/LiveMix 백업")); }
void LiveMixSettings::setBackupFolder (const juce::String& folder) { settings->setValue (Keys::backupFolder, folder.trim()); }
juce::String LiveMixSettings::getBackupUser() const { return settings->getValue (Keys::backupUser); }
void LiveMixSettings::setBackupUser (const juce::String& user) { settings->setValue (Keys::backupUser, user.trim()); }
juce::String LiveMixSettings::getBackupCreator() const { return settings->getValue (Keys::backupCreator); }
void LiveMixSettings::setBackupCreator (const juce::String& name) { settings->setValue (Keys::backupCreator, name.trim()); }
bool LiveMixSettings::getBackupRememberPassword() const { return settings->getBoolValue (Keys::backupRemember, false); }
void LiveMixSettings::setBackupRememberPassword (bool on) { settings->setValue (Keys::backupRemember, on); }

juce::String LiveMixSettings::getBackupPassword() const
{
   #if JUCE_WINDOWS
    PCREDENTIALW cred = nullptr;
    const auto target = WebDavBackup::credentialKeyFor (getBackupUrl(), getBackupUser());   // one entry per server + user

    if (CredReadW (target.toWideCharPointer(), CRED_TYPE_GENERIC, 0, &cred) && cred != nullptr)
    {
        const juce::String password = juce::String::fromUTF8 ((const char*) cred->CredentialBlob, (int) cred->CredentialBlobSize);
        CredFree (cred);
        return password;
    }
   #endif

    return {};
}

void LiveMixSettings::setBackupPassword (const juce::String& password)
{
   #if JUCE_WINDOWS
    const auto target = WebDavBackup::credentialKeyFor (getBackupUrl(), getBackupUser());

    if (password.isEmpty())
    {
        CredDeleteW (target.toWideCharPointer(), CRED_TYPE_GENERIC, 0);
        return;
    }

    const auto utf8 = password.toUTF8();
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<LPWSTR> (target.toWideCharPointer());
    cred.CredentialBlobSize = (DWORD) (utf8.sizeInBytes() - 1);
    cred.CredentialBlob = (LPBYTE) utf8.getAddress();
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    const juce::String user = getBackupUser();
    cred.UserName = const_cast<LPWSTR> (user.toWideCharPointer());
    CredWriteW (&cred, 0);
   #else
    juce::ignoreUnused (password);
   #endif
}

juce::String LiveMixSettings::getLanguage() const { return settings->getValue ("language"); }
void LiveMixSettings::setLanguage (Language selected)
{
    settings->setValue ("language", languageCode (selected));
    saveIfNeeded();
}
Language LiveMixSettings::resolveLanguage (unsigned displayLanguage, const juce::String& environment)
{
    const auto choice = chooseLanguage (getLanguage(), settings->containsKey (Keys::lastRunVersion), displayLanguage, environment);
    if (choice.save) setLanguage (choice.language);
    return choice.language;
}

juce::String LiveMixSettings::getLastRunVersion() const { return settings->getValue (Keys::lastRunVersion); }
void LiveMixSettings::setLastRunVersion (const juce::String& version) { settings->setValue (Keys::lastRunVersion, version); }

void LiveMixSettings::saveIfNeeded() { properties.saveIfNeeded(); }

} // namespace gocue::livemix
