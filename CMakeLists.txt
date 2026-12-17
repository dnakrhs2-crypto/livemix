cmake_minimum_required(VERSION 3.22)

project(Enqueue VERSION 0.17.12 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "Enqueue targets Windows only (ASIO / WASAPI output).")
endif()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# ---------------------------------------------------------------------------
# JUCE 8
#   Default: fetched from GitHub at configure time (tag 8.0.15).
#   Local checkout: -DFETCHCONTENT_SOURCE_DIR_JUCE=C:/path/to/JUCE
#   (see README.md / CMakeUserPresets.json)
# ---------------------------------------------------------------------------
include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG        8.0.15
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(JUCE)

# ---------------------------------------------------------------------------
# Steinberg VST2 SDK headers (optional, not in the repository): with them LiveMix can host VST2 plugins - off in the
# app until the operator switches it on. Without the folder the apps are VST3-only.
#   -DGOCUE_VST2_SDK_DIR=C:/path/with/pluginterfaces/vst2.x
# ---------------------------------------------------------------------------
set(GOCUE_VST2_SDK_DIR "C:/Users/claude/SDKs/VST2_SDK" CACHE PATH "Folder holding pluginterfaces/vst2.x/aeffect.h (VST2 hosting); missing = VST3 only")
set(GOCUE_HAS_VST2 0)
if(EXISTS "${GOCUE_VST2_SDK_DIR}/pluginterfaces/vst2.x/aeffectx.h")
    juce_set_vst2_sdk_path("${GOCUE_VST2_SDK_DIR}")
    set(GOCUE_HAS_VST2 1)
    message(STATUS "VST2 hosting: SDK at ${GOCUE_VST2_SDK_DIR}")
else()
    message(STATUS "VST2 hosting: no SDK at ${GOCUE_VST2_SDK_DIR} - VST3 only")
endif()

# ---------------------------------------------------------------------------
# Steinberg ASIO SDK (optional, downloaded separately, never committed)
#   -DASIO_SDK_DIR=C:/path/to/ASIOSDK   ->  JUCE_ASIO=1
# ---------------------------------------------------------------------------
include(cmake/AsioSdk.cmake)

# ---------------------------------------------------------------------------
# WinSparkle auto-update (optional, downloaded separately)
#   -DWINSPARKLE_DIR=C:/path/to/WinSparkle-0.9.4
#   -DGOCUE_APPCAST_URL=https://github.com/<owner>/<repo>/releases/latest/download/appcast.xml
#   -DGOCUE_EDDSA_PUBLIC_KEY=<base64 public key from winsparkle-tool>
# ---------------------------------------------------------------------------
include(cmake/WinSparkle.cmake)
set(GOCUE_APPCAST_URL "" CACHE STRING "WinSparkle appcast URL (empty disables update checks)")
set(GOCUE_EDDSA_PUBLIC_KEY "" CACHE STRING "Base64 EdDSA public key that verifies signed updates")

# ---------------------------------------------------------------------------
# Shared core: cue model + audio engine. An INTERFACE target so the sources
# (and the JUCE modules) are compiled into both the app and the test runner.
# ---------------------------------------------------------------------------
add_library(GoCueCore INTERFACE)

target_sources(GoCueCore INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/Cue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/MidiTrigger.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/MidiTriggerRules.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/MidiShortcutProfile.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/MidiInputService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/MidiTriggerRouter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/InputActivationTracker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/PanicGestureGate.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/CueList.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/ProjectSerializer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/SafeFileWrite.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/CueNumbering.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/CuePropertyPaste.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/LevelMatrix.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/AudioPatch.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/model/FadeCurve.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ProjectDocument.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/CueController.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/Scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/FadeRunner.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/VolumeCue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/BackupManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/SettingsMigration.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ShortcutCatalog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ShortcutKeyInput.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ShortcutProfile.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ShortcutService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ShortcutDisplay.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/PanicKeyHook.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/ShortcutRouter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/FullScreenMode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/YouTubeDownloader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/YouTubeTools.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/RegionLoopSource.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/ReadAheadSource.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/CuePlayer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/CueFileInfo.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/HighQualityResampler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AudioEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/LoudnessMeter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AutoLeveler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/LoudnessScan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/PluginChain.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/PluginHost.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/PluginScan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/PluginRuntimeCheck.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/PluginRuntimeHint.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/MediaFoundationAudioFormat.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/StretchSource.cpp)

target_include_directories(GoCueCore INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/signalsmith-stretch/include   # time-stretch (MIT, vendored headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/signalsmith-linear/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/r8brain)   # sample-rate conversion (MIT, vendored headers)

target_compile_definitions(GoCueCore INTERFACE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_ASIO=${GOCUE_HAS_ASIO}
    JUCE_WASAPI=1
    JUCE_DIRECTSOUND=0
    JUCE_USE_MP3AUDIOFORMAT=1
    JUCE_USE_FLAC=1
    JUCE_USE_OGGVORBIS=1
    JUCE_USE_WINDOWS_MEDIA_FORMAT=1
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_VST=${GOCUE_HAS_VST2}
    JUCE_PLUGINHOST_LADSPA=0
    JUCE_PLUGINHOST_LV2=0
    JUCE_MODAL_LOOPS_PERMITTED=0
    JUCE_STRICT_REFCOUNTEDPOINTER=1
    JUCE_DISPLAY_SPLASH_SCREEN=0)

if(GOCUE_HAS_ASIO)
    target_include_directories(GoCueCore INTERFACE ${GOCUE_ASIO_INCLUDE_DIR})
endif()

# Source files are UTF-8 (Korean UI strings).
target_compile_options(GoCueCore INTERFACE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

target_link_libraries(GoCueCore INTERFACE
    juce::juce_audio_basics
    juce::juce_audio_devices
    juce::juce_audio_formats
    juce::juce_audio_processors
    juce::juce_audio_utils
    juce::juce_core
    juce::juce_cryptography
    juce::juce_data_structures
    juce::juce_events
    juce::juce_graphics
    juce::juce_gui_basics
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags
    mfplat mfreadwrite mfuuid propsys ole32 delayimp   # Media Foundation AAC / M4A / WMA reader (delay-loaded: optional on Windows N)
    wer)   # Scan worker crash dialog suppression

# mfplat / mfreadwrite are missing on Windows N editions without the Media Feature Pack: delay-load them so the app
# still starts (MediaFoundationAudioFormat::isAvailable() probes the DLLs before touching them)
target_link_options(GoCueCore INTERFACE $<$<CXX_COMPILER_ID:MSVC>:/DELAYLOAD:mfplat.dll> $<$<CXX_COMPILER_ID:MSVC>:/DELAYLOAD:mfreadwrite.dll>)

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
include(cmake/AppVersion.cmake)

juce_add_gui_app(Enqueue
    PRODUCT_NAME "Enqueue"
    COMPANY_NAME "Gomtwigim"
    VERSION ${PROJECT_VERSION}
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon_512.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon_512.png"
    NEEDS_WEB_BROWSER FALSE
    NEEDS_CURL FALSE)

gocue_add_app_version(Enqueue)

# JUCE regenerates GoCue_resources.rc (VERSIONINFO) only when the icon changes, so on an
# incremental build a version bump would ship with the old file version. Drop a stale one here.
get_target_property(_gocue_generated_dir Enqueue JUCE_GENERATED_SOURCES_DIRECTORY)
set(_gocue_rc_file "${_gocue_generated_dir}/Enqueue_resources.rc")
if(EXISTS "${_gocue_rc_file}")
    file(READ "${_gocue_rc_file}" _gocue_rc_text)
    string(REPLACE "." "," _gocue_version_commas "${PROJECT_VERSION}")
    if(NOT _gocue_rc_text MATCHES "FILEVERSION[ \t]+${_gocue_version_commas},0")
        file(REMOVE "${_gocue_rc_file}")
        message(STATUS "Enqueue: version resource was stale -> regenerating for ${PROJECT_VERSION}")
    endif()
endif()

target_sources(Enqueue PRIVATE
    src/Main.cpp
    src/app/AppSettings.cpp
    src/app/Updater.cpp
    src/ui/MainComponent.cpp
    src/ui/TransportBar.cpp
    src/ui/CueTable.cpp
    src/ui/CueInspector.cpp
    src/ui/WaveformView.cpp
    src/ui/TimeLoopsPanel.cpp
    src/ui/PlaybackFields.cpp
    src/ui/GainControl.cpp
    src/ui/AudioSettingsDialog.cpp
    src/ui/WorkspaceSettingsDialog.cpp
    src/ui/KeyCapture.cpp
    src/ui/ShortcutSettingsTab.cpp
    src/ui/MidiInputSettingsPanel.cpp
    src/ui/CueMidiPanel.cpp
    src/ui/FooterBar.cpp
    src/ui/ActiveCuesPanel.cpp
    src/ui/ActiveCuesWindow.cpp
    src/ui/ContainerTabs.cpp
    src/ui/SplitDivider.cpp
    src/ui/ManualWindow.cpp
    src/ui/YouTubeWindow.cpp
    src/ui/CueCartView.cpp
    src/ui/PastePropertiesDialog.cpp
    src/ui/LevelMatrixComponent.cpp
    src/ui/PatchEditorDialog.cpp
    src/ui/AutoLevelDialog.cpp
    src/ui/CurveEditor.cpp
    src/ui/PluginWindows.cpp
    src/ui/PluginChainComponent.cpp
    src/ui/PluginManager.cpp
    src/ui/PluginDialogs.cpp)

target_compile_definitions(Enqueue PRIVATE
    JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:Enqueue,JUCE_PRODUCT_NAME>"
    GOCUE_HAS_WINSPARKLE=${GOCUE_HAS_WINSPARKLE}
    GOCUE_APPCAST_URL="${GOCUE_APPCAST_URL}"
    GOCUE_EDDSA_PUBLIC_KEY="${GOCUE_EDDSA_PUBLIC_KEY}")

include(cmake/EnqueueRemote.cmake)
target_link_libraries(Enqueue PRIVATE GoCueCore EnqueueRemote)

# Static VC runtime: the installed app must not depend on the VC++ redistributable.
set_property(TARGET Enqueue PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(GOCUE_HAS_WINSPARKLE)
    target_link_libraries(Enqueue PRIVATE gocue::winsparkle)
    add_custom_command(TARGET Enqueue POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOCUE_WINSPARKLE_DLL}" "$<TARGET_FILE_DIR:Enqueue>"
        COMMENT "Copying WinSparkle.dll next to Enqueue.exe")
endif()

set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT Enqueue)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
enable_testing()
# UPnP is used only by LiveMix. Keep the vendored client static and out of install/sample targets.
set(UPNPC_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(UPNPC_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(UPNPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UPNPC_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
set(UPNPC_NO_INSTALL ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/miniupnpc EXCLUDE_FROM_ALL)
set_property(TARGET libminiupnpc-static PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_compile_options(libminiupnpc-static PRIVATE $<$<C_COMPILER_ID:MSVC>:/utf-8>)
# LiveMix (the live mic VST3 host) shares the core: its model and engine are a second interface library
add_library(LiveMixCore INTERFACE)
juce_add_binary_data(LiveMixTranslations HEADER_NAME LiveMixStrings.h NAMESPACE LiveMixStrings
    SOURCES livemix/i18n/strings.json)
set_property(TARGET LiveMixTranslations PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(LiveMixCore INTERFACE LiveMixTranslations)
target_compile_features(LiveMixCore INTERFACE c_std_17)
target_sources(LiveMixCore INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/Localisation.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/AppRestart.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/shared/lm_asrc.c
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/MixModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/MixEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioAudio.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioPeaks.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioExport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioImport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/studio/StudioController.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/HostTransport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/AudioBackends.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/MonitorOutput.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ObsSender.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabProtocol.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabRawControl.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabSender.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabPlayout.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabRawPlayout.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabPlc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabTransport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabAudio.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabUpnp.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabHostCheck.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabRoom.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabSession.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/CollabPartnerDirectory.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ObsPluginInstaller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/MixDocument.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/MuteGroups.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlProtocol.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlState.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlDispatcher.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlPluginParams.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlDiscovery.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlSocket.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlServer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ControlLog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/LiveMixSettings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/GlobalHotkeys.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/TrackHotkeys.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/PluginPreset.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/PluginSet.cpp)
target_include_directories(LiveMixCore INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/shared)
target_link_libraries(LiveMixCore INTERFACE GoCueCore libminiupnpc-static)
if(WIN32)
    target_link_libraries(LiveMixCore INTERFACE bcrypt advapi32 version shell32 ole32 ws2_32 avrt)
endif()
target_sources(LiveMixCore INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/WebDavBackup.cpp)

set(LIVEMIX_VERSION "0.33.0")   # LiveMix version (the Enqueue version is the project version); not a cache variable: a bump must reach existing build trees
set(LIVEMIX_APPCAST_URL "" CACHE STRING "LiveMix WinSparkle appcast URL (empty disables update checks)")

# The online backup's server account is built into the app from a JSON file that lives outside the repository
# ({"url": "https://server:port", "share": "/backups", "user": ..., "password": ...}); without it the build has
# no online backup. The password goes in as hex so it is not a plain string in the binary.
set(LIVEMIX_BACKUP_ACCOUNT_FILE "C:/Users/claude/SDKs/gocue_release/livemix_backup.json" CACHE FILEPATH "JSON with the backup server account built into LiveMix (not in the repository)")
set(_livemix_backup_defs "")
if(EXISTS "${LIVEMIX_BACKUP_ACCOUNT_FILE}")
    file(READ "${LIVEMIX_BACKUP_ACCOUNT_FILE}" _livemix_backup_json)
    string(JSON _livemix_backup_url GET "${_livemix_backup_json}" url)
    string(JSON _livemix_backup_share GET "${_livemix_backup_json}" share)
    string(JSON _livemix_backup_user GET "${_livemix_backup_json}" user)
    string(JSON _livemix_backup_password GET "${_livemix_backup_json}" password)
    string(HEX "${_livemix_backup_password}" _livemix_backup_password_hex)
    set(_livemix_backup_defs
        LIVEMIX_BACKUP_URL="${_livemix_backup_url}"
        LIVEMIX_BACKUP_SHARE="${_livemix_backup_share}"
        LIVEMIX_BACKUP_USER="${_livemix_backup_user}"
        LIVEMIX_BACKUP_PASSWORD_HEX="${_livemix_backup_password_hex}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LIVEMIX_BACKUP_ACCOUNT_FILE}")
    message(STATUS "LiveMix: backup server account from ${LIVEMIX_BACKUP_ACCOUNT_FILE} (${_livemix_backup_url}${_livemix_backup_share}, ${_livemix_backup_user})")
else()
    message(STATUS "LiveMix: no backup server account file (${LIVEMIX_BACKUP_ACCOUNT_FILE}) - the online backup is off in this build")
endif()

juce_add_gui_app(LiveMix
    PRODUCT_NAME "LiveMix"
    COMPANY_NAME "Gomtwigim"
    VERSION ${LIVEMIX_VERSION}
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/livemix/assets/icon_512.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/livemix/assets/icon_512.png"
    NEEDS_WEB_BROWSER FALSE
    NEEDS_CURL FALSE)

gocue_add_app_version(LiveMix)

get_target_property(_livemix_generated_dir LiveMix JUCE_GENERATED_SOURCES_DIRECTORY)
set(_livemix_rc_file "${_livemix_generated_dir}/LiveMix_resources.rc")
if(EXISTS "${_livemix_rc_file}")
    file(READ "${_livemix_rc_file}" _livemix_rc_text)
    string(REPLACE "." "," _livemix_version_commas "${LIVEMIX_VERSION}")
    if(NOT _livemix_rc_text MATCHES "FILEVERSION[ \t]+${_livemix_version_commas},0")
        message(STATUS "LiveMix: version resource was stale -> regenerating for ${LIVEMIX_VERSION}")
        file(REMOVE "${_livemix_rc_file}")
    endif()
endif()

# Wiring tests use the production MainComponent and its single-slot callbacks.
add_library(LiveMixUI INTERFACE)
target_sources(LiveMixUI INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/MainComponent.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/TopBar.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/AuxCard.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/ChannelCard.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/MasterCard.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/ChainDrawer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/FxDrawer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/SettingsDialog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/PluginManagerWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/LoudnessWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/CollabWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/PluginGroupsWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/BackupDialog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioKeys.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioTimeline.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioTrackHeaders.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioToolbar.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioExportWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/livemix/src/ui/studio/StudioWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/Updater.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/PluginWindows.cpp)
target_link_libraries(LiveMixUI INTERFACE LiveMixCore)
target_sources(LiveMix PRIVATE livemix/src/Main.cpp)

target_include_directories(LiveMix PRIVATE livemix/src livemix/src/ui)
target_compile_definitions(LiveMix PRIVATE
    JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:LiveMix,JUCE_PRODUCT_NAME>"
    GOCUE_HAS_WINSPARKLE=${GOCUE_HAS_WINSPARKLE}
    GOCUE_APPCAST_URL="${LIVEMIX_APPCAST_URL}"
    GOCUE_EDDSA_PUBLIC_KEY="${GOCUE_EDDSA_PUBLIC_KEY}"
    ${_livemix_backup_defs})
target_link_libraries(LiveMix PRIVATE LiveMixUI)
set_property(TARGET LiveMix PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(GOCUE_HAS_WINSPARKLE)
    target_link_libraries(LiveMix PRIVATE gocue::winsparkle)
    add_custom_command(TARGET LiveMix POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOCUE_WINSPARKLE_DLL}" "$<TARGET_FILE_DIR:LiveMix>"
        COMMENT "Copying WinSparkle.dll next to LiveMix.exe")
endif()

# Not shipped: two copies on two PCs measure the 합방 network path with a test signal, with no audio device or window
# (livemix/tools/CollabProbe.cpp). Only built when asked for: --target LiveMixCollabProbe
juce_add_console_app(LiveMixCollabProbe PRODUCT_NAME "LiveMixCollabProbe" VERSION ${LIVEMIX_VERSION})
gocue_add_app_version(LiveMixCollabProbe)
target_sources(LiveMixCollabProbe PRIVATE livemix/tools/CollabProbe.cpp)
target_compile_definitions(LiveMixCollabProbe PRIVATE
    JUCE_APPLICATION_NAME_STRING="LiveMixCollabProbe"
    GOCUE_HAS_WINSPARKLE=0)
target_link_libraries(LiveMixCollabProbe PRIVATE LiveMixCore winmm)
set_property(TARGET LiveMixCollabProbe PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set_target_properties(LiveMixCollabProbe PROPERTIES EXCLUDE_FROM_ALL TRUE)

# LiveMix 0.17 rounds add their sources/probes in their own optional fragment (cmake/livemix017/Rn.cmake).
include(cmake/LiveMixWebRTC.cmake)
foreach(_livemix017_round RANGE 2 11)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/livemix017/R${_livemix017_round}.cmake" OPTIONAL)
endforeach()
unset(_livemix017_round)

add_subdirectory(tests)
option(GOCUE_BUILD_RECORDER "Build Recorder with the pinned FFmpeg SDK when available" ON)
if(GOCUE_BUILD_RECORDER)
    add_subdirectory(recorder)
endif()
