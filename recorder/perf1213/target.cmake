# Compile instrumented translation units into the probe only. Recorder and its static
# libraries keep their original source list. A changed anchor fails configuration.
set(audit "${CMAKE_CURRENT_LIST_DIR}")
add_executable(TallyPerf EXCLUDE_FROM_ALL "${audit}/TallyPerf.cpp"
    src/ui/RecorderTransportBar.cpp src/ui/TrackHeader.cpp src/ui/ClipInspector.cpp
    src/ui/MarkerPanel.cpp src/ui/MarkerColourSwatches.cpp src/ui/RecorderLookAndFeel.cpp)
target_link_libraries(TallyPerf PRIVATE RecorderImport RecorderTimelineLogic RecorderExport RecorderCore juce::juce_gui_extra)
set_property(TARGET TallyPerf PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_compile_options(TallyPerf PRIVATE /utf-8 /permissive- /EHsc)
target_include_directories(TallyPerf PRIVATE "${audit}")
add_custom_command(TARGET TallyPerf POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${_rec_dlls} "$<TARGET_FILE_DIR:TallyPerf>" VERBATIM)

function(instrument path)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/src/${path}.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    get_filename_component(directory "${source}" DIRECTORY)
    get_filename_component(name "${source}" NAME)
    set(out "${CMAKE_CURRENT_BINARY_DIR}/timed/${name}")
    file(READ "${source}" content)
    set(i 1)
    while(i LESS ARGC)
        set(anchor "${ARGV${i}}")
        math(EXPR i "${i}+1")
        string(FIND "${content}" "${anchor}" pos)
        if(pos LESS 0)
            message(FATAL_ERROR "Missing timing anchor in ${path}: ${anchor}")
        endif()
        string(REPLACE "${anchor}" "${ARGV${i}}" content "${content}")
        math(EXPR i "${i}+1")
    endwhile()
    file(CONFIGURE OUTPUT "${out}" CONTENT "#include \"Timing.h\"\n@content@" @ONLY)
    set_source_files_properties("${out}" PROPERTIES INCLUDE_DIRECTORIES "${directory}")
    if(path STREQUAL "record/TakeController")
        target_sources(RecorderDualProbe PRIVATE "${out}")
    else()
        target_sources(TallyPerf PRIVATE "${out}")
    endif()
endfunction()

instrument(model/RecorderModel "RecorderProject::validate() const\n{" "RecorderProject::validate() const\n{\n    timing::Scope measure{timing::validate};")
instrument(app/RecorderDocument
    "EditDelta delta; delta.projectId" "timing::Scope measure{timing::delta}; EditDelta delta; delta.projectId"
    "if (addHistory && sameEdit(" "{timing::Scope measure{timing::equality}; if (addHistory && sameEdit("
    "&& next.media == project->media) return juce::Result::ok();" "&& next.media == project->media) return juce::Result::ok();}"
    "RecorderDocument::preparePlan(const RecorderProject& next, std::shared_ptr<const CompiledRenderPlan>& plan)\n{"
    "RecorderDocument::preparePlan(const RecorderProject& next, std::shared_ptr<const CompiledRenderPlan>& plan)\n{\n    timing::Scope measure{timing::plan};")
instrument(model/ClipEdits
    "// Existing groups retain member order." "timing::Scope measure{timing::links}; // Existing groups retain member order."
    "void tidy()\n    {" "void tidy()\n    {\n        timing::Scope measure{timing::tidy};")
instrument(ui/TimelineView "juce::Rectangle<float> box)\n{" "juce::Rectangle<float> box)\n{\n    timing::Scope measure{timing::wave};")
instrument(media/MediaIndex
    "while ((code = av_read_frame" "{timing::Scope measure{timing::scan}; while ((code = av_read_frame"
    "if (code != AVERROR_EOF)" "} if (code != AVERROR_EOF)")
instrument(playback/VideoPlaybackEngine
    "namespace\n{\nstruct FormatInput" "#include \"SeekCheck.inc\"\nnamespace\n{\nstruct FormatInput")
instrument(playback/TimelineAudioRenderer "const auto count = static_cast<int>((b - a) * align);"
    "timing::Scope measure{timing::wav}; const auto count = static_cast<int>((b - a) * align);")
instrument(playback/PlaybackBlockQueue
    "if (!next->prepared.load(std::memory_order_acquire) ||"
    "if ((!next->prepared.load(std::memory_order_acquire) && (timing::unpreparedFrames = int(next->queued.load()), true)) ||")
instrument(app/RecorderSession
    "RecorderSession::RecorderSession(RecorderDocument&" "#include \"SessionAccess.inc\"\nRecorderSession::RecorderSession(RecorderDocument&"
    "void RecorderSession::scheduleDerived()\n{" "void RecorderSession::scheduleDerived()\n{\n    timing::Scope measure{timing::derived};")
instrument(video/GpuColourConverter
    "checkHr(s.context->Map(s.readback" "{timing::Scope measure{timing::gpuMap}; checkHr(s.context->Map(s.readback"
    "std::memcpy(surface.nv12.data(), mapped.pData" "} std::memcpy(surface.nv12.data(), mapped.pData")

# Cross-check the isolated header benchmark on actual RecorderProbe output.
target_compile_definitions(RecorderDualProbe PRIVATE RECORDER_PERF1213=1)
target_include_directories(RecorderDualProbe PRIVATE "${audit}")
instrument(record/TakeController
    "double placementMs = 0,"
    "double confirmMs=0, headerOpenMs=0, documentMs=0; int headerCount=0; double placementMs = 0,"
    "juce::FileInputStream input(file); std::uint8_t header[44]{};"
    "auto opened=timing::Clock::now(); juce::FileInputStream input(file); timing::finish(timing::headerOpen,opened); std::uint8_t header[44]{};"
    "const auto durable = std::clamp(std::min(std::int64_t(audioReport"
    "timing::counters={}; auto checking=timing::Clock::now(); const auto durable = std::clamp(std::min(std::int64_t(audioReport"
    "partial = partial || !asset.gaps.empty();"
    "partial = partial || !asset.gaps.empty(); confirmMs=timing::elapsed(checking); headerOpenMs=timing::counters.times[timing::headerOpen]; headerCount=int(timing::counters.calls[timing::headerOpen]);"
    "const auto published = s.finalizeAssets(true);"
    "auto updating=timing::Clock::now(); const auto published = s.finalizeAssets(true);"
    "s.work = launchTakeWorker(\"save\","
    "s.documentMs=timing::elapsed(updating); s.work = launchTakeWorker(\"save\","
    "jsonSet(v, \"stopToPlacementMs\", s.placementMs);"
    "jsonSet(v,\"headerCount\",s.headerCount); jsonSet(v,\"headerOpenMs\",s.headerOpenMs); jsonSet(v,\"confirmMs\",s.confirmMs); jsonSet(v,\"documentMs\",s.documentMs); jsonSet(v, \"stopToPlacementMs\", s.placementMs);")
set_property(SOURCE "${CMAKE_CURRENT_BINARY_DIR}/timed/TakeController.cpp" APPEND PROPERTY INCLUDE_DIRECTORIES "${audit}")

# Exercise the two original file validation routines without constructing a
# TakeController or opening any physical devices.
set(take "${CMAKE_CURRENT_SOURCE_DIR}/src/record/TakeController.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${take}")
file(READ "${take}" source)
string(FIND "${source}" "    void setChunks(MediaAsset&" start)
string(FIND "${source}" "    // Only the finalizer touches" end)
if(start LESS 0 OR end LESS_EQUAL start)
    message(FATAL_ERROR "Cannot find audio asset confirmation routines")
endif()
math(EXPR length "${end}-${start}")
string(SUBSTRING "${source}" ${start} ${length} confirm)
string(REPLACE "juce::FileInputStream input(file);"
    "auto opened=timing::Clock::now(); juce::FileInputStream input(file); timing::finish(timing::headerOpen,opened); timing::Scope checked{timing::headerCheck};"
    confirm "${confirm}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/timed/Confirm.inc" CONTENT "@confirm@" @ONLY)
target_include_directories(TallyPerf PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/timed")
