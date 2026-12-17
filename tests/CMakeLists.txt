juce_add_console_app(EnqueueTests PRODUCT_NAME "EnqueueTests")
gocue_add_app_version(EnqueueTests)

# A small Debug CRT allocation check for the new audio-thread PLC paths.
add_executable(LiveMixCollabPlcRealtimeTest EXCLUDE_FROM_ALL
    LiveMixCollabPlcRealtime.cpp ../livemix/src/CollabPlc.cpp)
target_include_directories(LiveMixCollabPlcRealtimeTest PRIVATE ../livemix/src)
set_property(TARGET LiveMixCollabPlcRealtimeTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Same recovery assertions against the frozen pre-FIX1 product C++; expected to
# fail. Built/run explicitly to retain the before evidence, never in the suite.
add_executable(LiveMixCollabPlcRecoveryBeforeTest EXCLUDE_FROM_ALL
    LiveMixCollabPlcRecoveryTests.cpp reference/plcBeforeFix1/CollabPlc.cpp)
target_include_directories(LiveMixCollabPlcRecoveryBeforeTest PRIVATE reference/plcBeforeFix1)
target_compile_definitions(LiveMixCollabPlcRecoveryBeforeTest PRIVATE LM_PLC_RECOVERY_STANDALONE=1)
set_property(TARGET LiveMixCollabPlcRecoveryBeforeTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

foreach(_plc_burst_target IN ITEMS LiveMixCollabPlcBurstBeforeTest LiveMixCollabPlcBurstTest)
    add_executable(${_plc_burst_target} EXCLUDE_FROM_ALL LiveMixCollabPlcBurstTests.cpp)
    target_compile_definitions(${_plc_burst_target} PRIVATE LM_PLC_BURST_STANDALONE=1)
    set_property(TARGET ${_plc_burst_target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
target_sources(LiveMixCollabPlcBurstBeforeTest PRIVATE reference/plcBeforeFix2/CollabPlc.cpp)
target_compile_definitions(LiveMixCollabPlcBurstBeforeTest PRIVATE LM_PLC_BURST_BEFORE=1)
target_sources(LiveMixCollabPlcBurstTest PRIVATE ../livemix/src/CollabPlc.cpp)
target_include_directories(LiveMixCollabPlcBurstTest PRIVATE ../livemix/src)

# Like the GUI apps, refresh JUCE's VERSIONINFO when the project version changes.
get_target_property(_enqueue_tests_generated_dir EnqueueTests JUCE_GENERATED_SOURCES_DIRECTORY)
set(_enqueue_tests_rc_file "${_enqueue_tests_generated_dir}/EnqueueTests_resources.rc")
if(EXISTS "${_enqueue_tests_rc_file}")
    file(READ "${_enqueue_tests_rc_file}" _enqueue_tests_rc_text)
    string(REPLACE "." "," _enqueue_tests_version_commas "${PROJECT_VERSION}")
    if(NOT _enqueue_tests_rc_text MATCHES "FILEVERSION[ \t]+${_enqueue_tests_version_commas},0")
        file(REMOVE "${_enqueue_tests_rc_file}")
        message(STATUS "EnqueueTests: version resource was stale -> regenerating for ${PROJECT_VERSION}")
    endif()
endif()

target_sources(EnqueueTests PRIVATE
    TestMain.cpp
    LiveMixStudioTests.cpp
    LiveMixStudioMarkerTests.cpp
    LiveMixStudioMarkerLaneTests.cpp
    LiveMixStudioMarkerShots.cpp
    LiveMixStudioPartnerTests.cpp
    LiveMixStudioCommandLineTests.cpp
    LiveMixStudioTimelineTests.cpp
    Audit1212L3Tests.cpp
    LiveMixLocalisationTests.cpp
    LiveMixI18nShotsTests.cpp
    LiveMixI18nShotsBackup.cpp
    AppVersionTests.cpp
    StartupAnnouncementTests.cpp
    UpdateSavePromptTests.cpp
    ManualWindowTests.cpp
    AutoLevelTests.cpp
    AutoLevelRenderTests.cpp
    AutoLevelIntegrationTests.cpp
    LoudnessScanTests.cpp
    ShortcutTests.cpp
    ShortcutRouterTests.cpp
    ShortcutUiTests.cpp
    MidiModelTests.cpp
    MidiRoutingTests.cpp
    MidiGoTests.cpp
    MidiDeviceTests.cpp
    MidiUiTests.cpp
    MidiMainComponentTests.cpp
    RemoteTests.cpp
    RemoteClient.cpp
    Audit1212E5aTests.cpp
    Audit1212E5bTests.cpp
    Audit1212E13vTests.cpp
    Audit1212E2aTests.cpp
    Audit1212E2bTests.cpp
    Audit1212E4vTests.cpp
    AuditFixUndoTests.cpp
    AuditFix0923EngineTests.cpp
    AuditFix0923CaptureFocusTests.cpp
    AuditFix0923UiTests.cpp
    AuditFix0923FinalTests.cpp
    ../src/ui/MainComponent.cpp
    ../src/ui/TransportBar.cpp
    ../src/ui/CueInspector.cpp
    ../src/ui/WaveformView.cpp
    ../src/ui/TimeLoopsPanel.cpp
    ../src/ui/PlaybackFields.cpp
    ../src/ui/GainControl.cpp
    ../src/ui/AudioSettingsDialog.cpp
    ../src/ui/WorkspaceSettingsDialog.cpp
    ../src/ui/FooterBar.cpp
    ../src/ui/ActiveCuesPanel.cpp
    ../src/ui/ActiveCuesWindow.cpp
    ../src/ui/ContainerTabs.cpp
    ../src/ui/SplitDivider.cpp
    ../src/ui/ManualWindow.cpp
    ../src/ui/YouTubeWindow.cpp
    ../src/ui/CueCartView.cpp
    ../src/ui/PastePropertiesDialog.cpp
    ../src/ui/PatchEditorDialog.cpp
    ../src/ui/AutoLevelDialog.cpp
    ../src/ui/CurveEditor.cpp
    ../src/ui/PluginChainComponent.cpp
    ../src/ui/PluginManager.cpp
    ../src/ui/PluginDialogs.cpp
    ../src/ui/KeyCapture.cpp
    ../src/ui/ShortcutSettingsTab.cpp
    ../src/ui/MidiInputSettingsPanel.cpp
    ../src/ui/CueMidiPanel.cpp
    ../src/app/AppSettings.cpp
    ../src/ui/CueTable.cpp
    ../src/ui/LevelMatrixComponent.cpp
    FadeEnvelopeTests.cpp
    EnvelopeTests.cpp
    ProjectHistoryTests.cpp
    ProjectDocumentTests.cpp
    SplitLayoutTests.cpp
    E06LayoutTests.cpp
    CueOrderTests.cpp
    DeviceProbeTests.cpp
    OutputLimitTests.cpp
    SettingsMigrationTests.cpp
    ProjectFileExtensionTests.cpp
    LiveLoopTests.cpp
    WmaDecodeTests.cpp
    PanicGateTests.cpp
    HotkeyLoadTests.cpp
    SafeSaveTests.cpp
    MixSessionTests.cpp
    LiveMixAsrcTests.cpp
    LiveMixCollabProtocolTests.cpp
    LiveMixCollabRawProtocolTests.cpp
    LiveMixCollabRawSubscriptionTests.cpp
    LiveMixCollabRawSenderTests.cpp
    LiveMixCollabRawPlayoutTests.cpp
    reference/CollabPlayoutW1a.cpp
    LiveMixCollabPlayoutTests.cpp
    LiveMixCollabPlcTests.cpp
    LiveMixCollabPlcRecoveryTests.cpp
    LiveMixCollabPlcBurstTests.cpp
    reference/CollabPlayout0176.cpp
    LiveMixCollabSenderTests.cpp
    LiveMixCollabTransportTests.cpp
    LiveMixCollabEngineTests.cpp
    LiveMixCollabSessionTests.cpp
    LiveMixCollabStudioTests.cpp
    LiveMixCollabTakeClockTests.cpp
    LiveMixCollabPauseTests.cpp
    LiveMixCollabWindowTests.cpp
    LiveMixMonitorTests.cpp
    MixEngineTests.cpp
    LiveMixRealDeviceTests.cpp
    LiveMixAsioChannelTests.cpp
    LiveMixObsSenderTests.cpp
    LiveMixObsInstallerTests.cpp
    LiveMixShellPluginTests.cpp
    LiveMixBundledPluginsTests.cpp
    LiveMixGDenoiseTests.cpp
    EnqueuePluginScanTests.cpp
    PluginRuntimeCheckTests.cpp
    PluginRuntimeHintTests.cpp
    LiveMixRealPluginScanTests.cpp
    WebDavBackupTests.cpp
    MixDocumentTests.cpp
    ChannelCardTests.cpp
    MasterCardTests.cpp
    MuteGroupsTests.cpp
    LiveMixTrackOnOffTests.cpp
    LiveMixMuteButtonTests.cpp
    LiveMixMonitorOffTests.cpp
    LiveMixChannelAddLockTests.cpp
    LiveMixStudioReturnKeyTests.cpp
    LiveMixNameFitTests.cpp
    ControlProtocolTests.cpp
    ControlPluginParamsTests.cpp
    ControlDispatcherTests.cpp
    ControlStateTests.cpp
    ControlServerTests.cpp
    AuditL1Tests.cpp
    Audit1212L1vTests.cpp
    Audit1212L24vTests.cpp
    Audit1212L56vTests.cpp
    AuditFix0923LiveMixTests.cpp
    LiveMixPluginTransitionTests.cpp
    LiveMixTransportTests.cpp
    LiveMixSilentPluginEditsTests.cpp
    LiveMixPluginGroupWindowsTests.cpp
    LiveMixTransportProbeTests.cpp
    PluginPresetTests.cpp
    PluginSetTests.cpp
    PluginSearchTests.cpp
    LoudnessMeterTests.cpp
    LoudnessAverageTests.cpp
    UiScaleTests.cpp
    FullScreenTests.cpp
    FullScreenUiTests.cpp
    SpaceBarPlayPauseTests.cpp
    WaveHeightTests.cpp
    PlayTabGainTests.cpp
    PlayTabFadeInTests.cpp
    BasicPlaybackFieldsTests.cpp
    CartScrollTests.cpp
    GainUnitTests.cpp
    TabReorderTests.cpp
    ReopenLastProjectTests.cpp
    CueIconsTests.cpp
    WaitProgressTests.cpp
    FadeOutSettingTests.cpp
    OutputDiagnosticsTests.cpp
    ResamplerTests.cpp
    CueListTests.cpp
    YouTubeDownloaderTests.cpp
    CueNumberingTests.cpp
    CuePropertyPasteTests.cpp
    LevelMatrixTests.cpp
    AudioPatchTests.cpp
    MediaFoundationTests.cpp
    Mp3DecodeTests.cpp
    FadeCurveTests.cpp
    FadeRunnerTests.cpp
    VolumeCueTests.cpp
    VolumeCueInspectorTests.cpp
    ActiveCuesWindowTests.cpp
    SchedulerTests.cpp
    ProjectSerializerTests.cpp
    AudioEngineTests.cpp
    RegionPlaybackTests.cpp
    CueControllerTests.cpp
    StandbyAfterGoTests.cpp
    StandbySettingRowTests.cpp
    AuditFixCueTests.cpp
    AuditFix0923CueTests.cpp
    BackupManagerTests.cpp
    PluginChainTests.cpp
    RealVst3Tests.cpp)

target_compile_definitions(EnqueueTests PRIVATE
    JUCE_APPLICATION_NAME_STRING="EnqueueTests"
    GOCUE_HAS_WINSPARKLE=0)

target_link_libraries(EnqueueTests PRIVATE GoCueCore LiveMixUI EnqueueRemote)

# Runtime test data keeps the expected PROJECT_VERSION out of compile definitions.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/AppVersion.expected" CONTENT "${PROJECT_VERSION}\n" @ONLY)
set_property(SOURCE AppVersionTests.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "GOCUE_EXPECTED_APP_VERSION_FILE=\"${CMAKE_CURRENT_BINARY_DIR}/AppVersion.expected\"")

# Tiny real VERSIONINFO-bearing DLLs: installer tests exercise the Windows version reader,
# copy them only into temporary roots, and never load OBS or depend on a plugin build.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/obs_installer_fixture.c"
    CONTENT "__declspec(dllexport) int fixture(void) { return 1; }\n" @ONLY)
foreach(_fixture IN ITEMS OLD CURRENT OBS32 OBS33)
    if(_fixture STREQUAL "OLD")
        set(_fixture_version "0,10,0,0")
    elseif(_fixture STREQUAL "CURRENT")
        set(_fixture_version "0,11,0,0")
    elseif(_fixture STREQUAL "OBS32")
        set(_fixture_version "32,1,2,0")
    else()
        set(_fixture_version "33,0,0,0")
    endif()
    set(_fixture_rc "${CMAKE_CURRENT_BINARY_DIR}/obs_installer_${_fixture}.rc")
    file(CONFIGURE OUTPUT "${_fixture_rc}"
        CONTENT "#include <windows.h>\n1 VERSIONINFO\nFILEVERSION ${_fixture_version}\nPRODUCTVERSION ${_fixture_version}\nFILEOS VOS_NT_WINDOWS32\nFILETYPE VFT_DLL\nBEGIN\nEND\n" @ONLY)
    add_library(ObsInstallerFixture${_fixture} SHARED "${CMAKE_CURRENT_BINARY_DIR}/obs_installer_fixture.c" "${_fixture_rc}")
    set_property(TARGET ObsInstallerFixture${_fixture} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_dependencies(EnqueueTests ObsInstallerFixture${_fixture})
    target_compile_definitions(EnqueueTests PRIVATE "LM_OBS_TEST_${_fixture}_DLL=\"$<TARGET_FILE:ObsInstallerFixture${_fixture}>\"")
endforeach()

# Real multi-class VST3 modules built from the SDK interfaces, without JUCE's plugin client.
set_property(SOURCE LiveMixShellPluginTests.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
    "${juce_SOURCE_DIR}/modules/juce_audio_processors_headless/format_types/VST3_SDK")
set(_fixture_kind 0)
foreach(_fixture IN ITEMS Shell Crasher Hang Empty Params Resume)
    set(_fixture_target LiveMixVst3${_fixture})
    set(_fixture_name "LiveMix Test ${_fixture}")
    set(_fixture_bundle "${CMAKE_CURRENT_BINARY_DIR}/vst3-fixtures/$<CONFIG>/${_fixture_name}.vst3")
    add_library(${_fixture_target} SHARED LiveMixVst3Fixture.cpp)
    target_include_directories(${_fixture_target} PRIVATE
        "${juce_SOURCE_DIR}/modules/juce_audio_processors_headless/format_types/VST3_SDK")
    target_compile_definitions(${_fixture_target} PRIVATE LM_FIXTURE_KIND=${_fixture_kind} NOMINMAX)
    set_property(TARGET ${_fixture_target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_custom_command(TARGET ${_fixture_target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_fixture_bundle}/Contents/x86_64-win"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${_fixture_target}>"
            "${_fixture_bundle}/Contents/x86_64-win/${_fixture_name}.vst3"
        VERBATIM)
    add_dependencies(EnqueueTests ${_fixture_target})
    string(TOUPPER "${_fixture}" _fixture_upper)
    if(_fixture STREQUAL "Params")
        set_property(SOURCE ControlPluginParamsTests.cpp ControlServerTests.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS "LM_VST3_PARAMS=\"${_fixture_bundle}\"")
    elseif(_fixture STREQUAL "Resume")
        set_property(SOURCE MixEngineTests.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS "LM_VST3_RESUME=\"${_fixture_bundle}\"")
    else()
        target_compile_definitions(EnqueueTests PRIVATE "LM_VST3_${_fixture_upper}=\"${_fixture_bundle}\"")
    endif()
    math(EXPR _fixture_kind "${_fixture_kind} + 1")
endforeach()
add_dependencies(EnqueueTests LiveMix Enqueue)
target_compile_definitions(EnqueueTests PRIVATE
    "LM_SCAN_WORKER_EXE=\"$<TARGET_FILE:LiveMix>\""
    "ENQUEUE_SCAN_WORKER_EXE=\"$<TARGET_FILE:Enqueue>\"")

# Compile the same C17 implementation with allocator hooks, including in Release.
# No global allocator overrides: unrelated JUCE and UI tests retain their allocator.
set(_asrc_probe "${CMAKE_CURRENT_BINARY_DIR}/lm_asrc_allocation_probe.c")
file(GENERATE OUTPUT "${_asrc_probe}" CONTENT "
#include <stdlib.h>
#include \"lm_obs_protocol.h\"
void* lm_test_malloc(size_t);
void* lm_test_calloc(size_t, size_t);
void* lm_test_realloc(void*, size_t);
void lm_test_free(void*);
#define malloc lm_test_malloc
#define calloc lm_test_calloc
#define realloc lm_test_realloc
#define free lm_test_free
#define lm_asrc_size lm_test_asrc_size
#define lm_asrc_init lm_test_asrc_init
#define lm_asrc_reset lm_test_asrc_reset
#define lm_asrc_input_offset lm_test_asrc_input_offset
#define lm_asrc_prime lm_test_asrc_prime
#define lm_asrc_align_clock_and_clear_history lm_test_asrc_align_clock_and_clear_history
#define lm_asrc_set_correction_ppm lm_test_asrc_set_correction_ppm
#define lm_asrc_process lm_test_asrc_process
#define lm_asrc_latency_input_frames lm_test_asrc_latency_input_frames
#define lm_drift_init lm_test_drift_init
#define lm_drift_update lm_test_drift_update
#include \"${PROJECT_SOURCE_DIR}/livemix/shared/lm_asrc.c\"
")
target_sources(EnqueueTests PRIVATE "${_asrc_probe}")

set_property(TARGET EnqueueTests PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_test(NAME EnqueueUnitTests COMMAND EnqueueTests)
add_test(NAME EnqueueGateShortTests COMMAND EnqueueTests --skip-file "${CMAKE_CURRENT_SOURCE_DIR}/release_gate_skip.txt")
target_compile_definitions(EnqueueTests PRIVATE LIVEMIX_TEST_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
target_compile_definitions(EnqueueTests PRIVATE LIVEMIX_I18N_SHOTS_APP_VERSION="${LIVEMIX_VERSION}")
add_test(NAME EnqueueMidiLoadTests COMMAND EnqueueTests --midi-load)
set_tests_properties(EnqueueMidiLoadTests PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS "midi;load")

# LiveMix 0.17 rounds own their fragment; this shared registration stays unchanged.
# OPTIONAL permits a round to be absent. Empty fragments are valid as well.
foreach(_livemix017_round RANGE 1 11)
    include("${CMAKE_CURRENT_LIST_DIR}/livemix017/R${_livemix017_round}.cmake" OPTIONAL)
endforeach()
unset(_livemix017_round)
