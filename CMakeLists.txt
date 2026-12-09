cmake_minimum_required(VERSION 3.25)
project(ace68k VERSION 1.0.1 LANGUAGES CXX)

add_library(ace68k_cpu STATIC src/cpu/m68000.cpp)
target_include_directories(ace68k_cpu PUBLIC src)
target_compile_features(ace68k_cpu PUBLIC cxx_std_20)

add_library(ace68k_machine STATIC
    third_party/ace88/d88.cpp
    third_party/ymfm/ymfm_opm.cpp
    src/media/floppy_image.cpp
    src/machine/x68000.cpp
    src/machine/x68000_audio.cpp
    src/machine/x68000_dma.cpp
    src/machine/x68000_fdc.cpp
    src/machine/x68000_hard_disk.cpp
    src/machine/x68000_mfp.cpp
    src/machine/x68000_midi.cpp
    src/machine/x68000_scc.cpp
    src/machine/x68000_system_io.cpp
    src/machine/x68000_video.cpp)
target_link_libraries(ace68k_machine PUBLIC ace68k_cpu)
target_include_directories(ace68k_machine PUBLIC third_party/ace88)
target_include_directories(ace68k_machine SYSTEM PUBLIC third_party/ymfm)

add_executable(ace68k_trace tools/ipl_trace.cpp)
target_link_libraries(ace68k_trace PRIVATE ace68k_machine)

if(WIN32)
    add_executable(ace68k_wasapi_capture EXCLUDE_FROM_ALL tools/wasapi_capture.cpp)
    target_compile_features(ace68k_wasapi_capture PRIVATE cxx_std_20)
    target_link_libraries(ace68k_wasapi_capture PRIVATE Mmdevapi Ole32)
endif()

option(ACE68K_BUILD_FRONTEND "Build the Windows SDL3 frontend" OFF)
if(ACE68K_BUILD_FRONTEND)
    find_package(SDL3 3.4.20 EXACT CONFIG REQUIRED COMPONENTS SDL3-shared)
    enable_language(RC)
    configure_file(src/frontend/ace68k.rc.in ace68k.rc @ONLY)
    add_library(ace68k_windows_settings STATIC src/frontend/windows_settings.cpp)
    target_link_libraries(ace68k_windows_settings PUBLIC ace68k_machine)
    target_include_directories(ace68k_windows_settings SYSTEM PRIVATE third_party)
    add_executable(ace68k WIN32 src/frontend/windows_main.cpp src/frontend/audio_resampler.cpp src/frontend/gamepads.cpp
        src/frontend/windows_midi.cpp
        "${CMAKE_CURRENT_BINARY_DIR}/ace68k.rc")
    target_link_libraries(ace68k PRIVATE ace68k_windows_settings SDL3::SDL3-shared comctl32 comdlg32 version winmm)
    if(MSVC)
        target_compile_options(ace68k PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
    endif()
    add_custom_command(TARGET ace68k POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:SDL3::SDL3-shared>" "$<TARGET_FILE_DIR:ace68k>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SDL3_DIR}/../LICENSE.txt" "$<TARGET_FILE_DIR:ace68k>/SDL3-LICENSE.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/LICENSE.MIT" "$<TARGET_FILE_DIR:ace68k>/nlohmann-json-LICENSE.txt"
        VERBATIM)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(wasapi_pcm_tests tests/wasapi_pcm.cpp)
    target_compile_features(wasapi_pcm_tests PRIVATE cxx_std_20)
    target_include_directories(wasapi_pcm_tests PRIVATE tools)
    add_test(NAME wasapi_pcm COMMAND wasapi_pcm_tests)
    if(TARGET ace68k)
        add_executable(windows_settings_tests tests/windows_settings.cpp)
        target_link_libraries(windows_settings_tests PRIVATE ace68k_windows_settings)
        add_test(NAME windows_settings COMMAND windows_settings_tests "${CMAKE_CURRENT_BINARY_DIR}")
        add_test(NAME windows_options COMMAND ${CMAKE_COMMAND}
            "-DACE68K_EXE=$<TARGET_FILE:ace68k>" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/windows_options.cmake")
        add_executable(ch68_scaling_reference EXCLUDE_FROM_ALL tests/ch68_scaling_reference.cpp)
        target_compile_features(ch68_scaling_reference PRIVATE cxx_std_20)
        target_link_libraries(ch68_scaling_reference PRIVATE SDL3::SDL3-shared)
        add_executable(windows_gamepad_tests tests/windows_gamepads.cpp src/frontend/gamepads.cpp)
        target_link_libraries(windows_gamepad_tests PRIVATE ace68k_machine SDL3::SDL3-shared)
        add_dependencies(windows_gamepad_tests ace68k)
        add_test(NAME windows_gamepads COMMAND windows_gamepad_tests)
        add_executable(windows_midi_tests tests/windows_midi.cpp src/frontend/windows_midi.cpp)
        target_include_directories(windows_midi_tests PRIVATE src)
        target_compile_features(windows_midi_tests PRIVATE cxx_std_20)
        target_link_libraries(windows_midi_tests PRIVATE winmm)
        add_test(NAME windows_midi COMMAND windows_midi_tests)
    endif()
    add_executable(x68000_tests tests/x68000.cpp)
    target_link_libraries(x68000_tests PRIVATE ace68k_machine)
    add_test(NAME x68000_machine COMMAND x68000_tests)
    add_executable(x68000_midi_tests tests/x68000_midi.cpp)
    target_link_libraries(x68000_midi_tests PRIVATE ace68k_machine)
    add_test(NAME x68000_midi COMMAND x68000_midi_tests)
    add_test(NAME x68000_tvram COMMAND x68000_tests tvram)
    add_test(NAME x68000_sync COMMAND x68000_tests sync)
    add_test(NAME x68000_text_raster_copy COMMAND x68000_tests text_raster_copy)
    add_test(NAME x68000_text_scanline COMMAND x68000_tests text_scanline)
    add_test(NAME x68000_guest_display COMMAND x68000_tests guest_display)
    add_test(NAME x68000_mfp COMMAND x68000_tests mfp)
    add_test(NAME x68000_input COMMAND x68000_tests input)
    add_test(NAME x68000_system_io COMMAND x68000_tests system_io)
    add_test(NAME x68000_guest_irq COMMAND x68000_tests guest_irq)
    add_test(NAME x68000_disk COMMAND x68000_tests disk)
    add_test(NAME x68000_floppy_drives COMMAND x68000_tests floppy_drives)
    add_test(NAME x68000_floppy_timing COMMAND x68000_tests floppy_timing)
    add_test(NAME x68000_format_track COMMAND x68000_tests format_track)
    add_test(NAME x68000_media COMMAND x68000_tests media)
    add_executable(x68000_graphics_tests tests/x68000_graphics.cpp)
    target_link_libraries(x68000_graphics_tests PRIVATE ace68k_machine)
    add_test(NAME x68000_gvram COMMAND x68000_graphics_tests bus)
    add_test(NAME x68000_vram_wait COMMAND x68000_graphics_tests vram_wait)
    add_test(NAME x68000_graphics_modes COMMAND x68000_graphics_tests modes)
    add_test(NAME x68000_graphics_raster COMMAND x68000_graphics_tests raster)
    add_test(NAME x68000_graphics_clear COMMAND x68000_graphics_tests clear)
    add_test(NAME x68000_sprites COMMAND x68000_graphics_tests sprites)
    add_test(NAME x68000_background COMMAND x68000_graphics_tests background)
    add_test(NAME x68000_video_priority COMMAND x68000_graphics_tests priority)
    add_test(NAME x68000_video_double_scan COMMAND x68000_graphics_tests double_scan)
    add_test(NAME x68000_video_pixel_aspect COMMAND x68000_graphics_tests pixel_aspect)
    add_executable(x68000_audio_tests tests/x68000_audio.cpp src/frontend/audio_resampler.cpp)
    target_link_libraries(x68000_audio_tests PRIVATE ace68k_machine)
    add_test(NAME x68000_opm COMMAND x68000_audio_tests opm)
    add_test(NAME x68000_audio_dma COMMAND x68000_audio_tests dma)
    add_test(NAME x68000_adpcm_pcm COMMAND x68000_audio_tests pcm)
    add_test(NAME x68000_adpcm_resumption COMMAND x68000_audio_tests adpcm_resumption)
    add_test(NAME x68000_adpcm_padding COMMAND x68000_audio_tests adpcm_padding)
    add_test(NAME x68000_analog_audio COMMAND x68000_audio_tests analog)
    add_test(NAME x68000_guest_audio COMMAND x68000_audio_tests guest)
    add_test(NAME x68000_audio_resampling COMMAND x68000_audio_tests resampling)
    add_executable(x68000_storage_tests tests/x68000_storage.cpp)
    target_link_libraries(x68000_storage_tests PRIVATE ace68k_machine)
    add_test(NAME x68000_expansion_ram COMMAND x68000_storage_tests ram)
    add_test(NAME x68000_xvi_clock COMMAND x68000_storage_tests clock)
    add_test(NAME x68000_sasi COMMAND x68000_storage_tests sasi)
    add_test(NAME x68000_scsi COMMAND x68000_storage_tests scsi)
    add_test(NAME x68000_scsi_targets COMMAND x68000_storage_tests scsi-targets)
    add_test(NAME x68000_scsi_file COMMAND x68000_storage_tests scsi-file "${CMAKE_CURRENT_BINARY_DIR}/scsi-file-test.hds")
    add_executable(m68000_tests tests/m68000.cpp)
    target_link_libraries(m68000_tests PRIVATE ace68k_cpu)
    add_test(NAME m68000 COMMAND m68000_tests)
    add_test(NAME m68000_arithmetic COMMAND m68000_tests arithmetic)
    add_test(NAME m68000_control COMMAND m68000_tests control)
    add_test(NAME m68000_extended COMMAND m68000_tests extended)
    add_test(NAME m68000_exceptions COMMAND m68000_tests exceptions)
    add_test(NAME m68000_prefetch COMMAND m68000_tests prefetch)
    add_test(NAME m68000_decode COMMAND m68000_tests decode)
    add_test(NAME m68000_division COMMAND m68000_tests division)
    add_executable(m68000_corpus tests/m68000_corpus.cpp)
    target_link_libraries(m68000_corpus PRIVATE ace68k_cpu)
endif()
