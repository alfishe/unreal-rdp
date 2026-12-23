cmake_minimum_required(VERSION 3.25)
project(unreal-rdp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  # in the cache, so tools (tests/bench) can see what the build is
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  freerdp-server3 freerdp3 winpr3
  libpipewire-0.3 gio-2.0
  egl gl gbm libdrm
  ffnvcodec)
find_package(Threads REQUIRED)
# the Rockchip hardware encoder, on boards with MPP installed
pkg_check_modules(MPP IMPORTED_TARGET rockchip_mpp)
# builds for such a board set this: without MPP the server would encode on the CPU without a word
option(URDP_REQUIRE_MPP "Fail unless the Rockchip hardware encoder is built in" OFF)
if(URDP_REQUIRE_MPP AND NOT MPP_FOUND)
  message(FATAL_ERROR "URDP_REQUIRE_MPP is set, but pkg-config finds no rockchip_mpp (MPP headers missing?)")
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# sound codecs (vendored, 3rdparty/README.md); before our warning flags
# matter to them, they switch theirs off
# AAC through Fraunhofer FDK AAC (3rdparty/fdk-aac). Its license is not compatible with the GPL:
# a binary built with it may not be distributed. Off: no AAC, the other sound formats stay.
option(URDP_FDK_AAC "AAC sound (Fraunhofer FDK AAC, not GPL compatible)" OFF)
include(3rdparty/audio_codecs.cmake)
include(3rdparty/stb.cmake)

# Code without system dependencies, unit tested
add_library(urdp_core STATIC
  src/audio/audio_codec.cpp
  src/audio/audio_codec_ext.cpp
  src/audio/audio_ring.cpp
  src/audio/media_clock.cpp
  src/capture/rate_lift.cpp
  src/auth/auth.cpp
  src/clip/clip_formats.cpp
  src/clip/clip_bridge.cpp
  src/clip/clip_thread.cpp
  src/util/crash.cpp
  src/encode/avc444_layout.cpp
  src/encode/h264_ltr_fix.cpp
  src/pipeline/avc444_motion.cpp
  src/pipeline/band_layout.cpp
  src/pipeline/flow_control.cpp
  src/pipeline/frame_pacer.cpp
  src/pipeline/qoe_stats.cpp
  src/rdp/display_layout.cpp
  src/rdp/keymap.cpp
  src/rdp/pointer.cpp
  src/session/desktop_session.cpp
  src/util/log.cpp)
target_include_directories(urdp_core PUBLIC src)
target_link_libraries(urdp_core PUBLIC urdp3p_opus urdp3p_shine urdp3p_minimp3 urdp3p_stb)
if(URDP_FDK_AAC)
    target_link_libraries(urdp_core PUBLIC urdp3p_fdkaac)
    target_compile_definitions(urdp_core PUBLIC URDP_AAC=1)
endif()
# spa headers only (cursor metadata structs)
pkg_check_modules(SPA REQUIRED IMPORTED_TARGET libspa-0.2)
target_link_libraries(urdp_core PUBLIC PkgConfig::SPA)

# PAM (libpam0g-dev / pam-devel)
find_library(PAM_LIBRARY pam REQUIRED)
find_path(PAM_INCLUDE_DIR security/pam_appl.h REQUIRED)
add_library(urdp_pam STATIC src/auth/pam_auth.cpp)
target_include_directories(urdp_pam PUBLIC ${PAM_INCLUDE_DIR})
target_link_libraries(urdp_pam PUBLIC urdp_core ${PAM_LIBRARY})

add_executable(unreal-rdp
  src/main.cpp
  src/util/rt_priority.cpp
  src/capture/audio_sink.cpp
  src/capture/dmabuf_sync.cpp
  src/capture/egl_context.cpp
  src/capture/deadline_timer.cpp
  src/capture/loop_call.cpp
  src/capture/mutter_session.cpp
  src/capture/settle_queue.cpp
  src/capture/pipewire_stream.cpp
  src/encode/avc444_split_gl.cpp
  src/encode/nvenc_gl.cpp
  src/encode/software_gl.cpp
  src/encode/x264_codec.cpp
  src/encode/openh264_codec.cpp
  src/encode/encoder_factory.cpp
  src/pipeline/gpu_wait.cpp
  src/pipeline/pipeline.cpp
  src/rdp/clip_channel.cpp
  src/rdp/peer.cpp
  src/rdp/server.cpp
  src/session/bus_forward.cpp
  src/session/headless_shell.cpp
  src/session/runtime_files.cpp
  src/session/session_manager.cpp
  src/session/session_procs.cpp)
if(MPP_FOUND)
  add_library(urdp_mpp STATIC src/encode/mpp_codec.cpp)
  target_compile_definitions(urdp_mpp PUBLIC URDP_MPP=1)
  target_link_libraries(urdp_mpp PUBLIC urdp_core PkgConfig::DEPS PkgConfig::MPP)
  set(URDP_MPP_LIB urdp_mpp)
endif()
target_link_libraries(unreal-rdp PRIVATE ${URDP_MPP_LIB} urdp_core urdp_pam PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
# x264's and OpenH264's APIs only: the libraries are loaded at run time
target_include_directories(unreal-rdp PRIVATE 3rdparty/x264 3rdparty/openh264)

include(CTest)
if(BUILD_TESTING)
  foreach(t audio_codec audio_ring avc444_motion cadence cycle_watch clip_bridge clip_formats clip_thread crash media_clock rate_lift auth band_layout client_quirks desktop_session display_layout flow_control frame_pacer keymap pointer qoe_stats refresh_request)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE urdp_core)
    add_test(NAME ${t} COMMAND test_${t})
  endforeach()
  add_executable(test_h264_ltr_fix tests/test_h264_ltr_fix.cpp)
  target_link_libraries(test_h264_ltr_fix PRIVATE urdp_core)
  target_compile_definitions(test_h264_ltr_fix PRIVATE URDP_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME h264_ltr_fix COMMAND test_h264_ltr_fix)
  set_tests_properties(h264_ltr_fix PROPERTIES SKIP_RETURN_CODE 77)
  # the real PAM library with a test module and service files of its own
  add_library(pam_urdp_test MODULE tests/pam/pam_urdp_test.cpp)
  set_target_properties(pam_urdp_test PROPERTIES PREFIX "")
  target_include_directories(pam_urdp_test PRIVATE ${PAM_INCLUDE_DIR})
  target_link_libraries(pam_urdp_test PRIVATE ${PAM_LIBRARY})
  add_executable(test_pam_auth tests/test_pam_auth.cpp)
  target_link_libraries(test_pam_auth PRIVATE urdp_pam)
  target_compile_definitions(test_pam_auth PRIVATE URDP_TEST_PAM_MODULE="$<TARGET_FILE:pam_urdp_test>")
  add_dependencies(test_pam_auth pam_urdp_test)
  add_test(NAME pam_auth COMMAND test_pam_auth)
  # needs a GPU for the DMA-BUF part, skips it without one
  add_executable(test_dmabuf_sync tests/test_dmabuf_sync.cpp src/capture/dmabuf_sync.cpp)
  target_include_directories(test_dmabuf_sync PRIVATE src)
  target_link_libraries(test_dmabuf_sync PRIVATE PkgConfig::DEPS)
  add_test(NAME dmabuf_sync COMMAND test_dmabuf_sync)
  # the GL calls are the test's own, no GPU needed
  add_executable(test_gpu_wait tests/test_gpu_wait.cpp src/pipeline/gpu_wait.cpp)
  target_link_libraries(test_gpu_wait PRIVATE urdp_core)
  add_test(NAME gpu_wait COMMAND test_gpu_wait)
  # a PipeWire thread loop, no daemon needed
  add_executable(test_loop_call tests/test_loop_call.cpp src/capture/loop_call.cpp)
  target_link_libraries(test_loop_call PRIVATE urdp_core PkgConfig::DEPS Threads::Threads)
  add_test(NAME loop_call COMMAND test_loop_call)
  add_executable(test_deadline_timer tests/test_deadline_timer.cpp src/capture/deadline_timer.cpp)
  target_link_libraries(test_deadline_timer PRIVATE urdp_core Threads::Threads)
  add_test(NAME deadline_timer COMMAND test_deadline_timer)
  add_executable(test_settle_queue tests/test_settle_queue.cpp src/capture/settle_queue.cpp)
  target_include_directories(test_settle_queue PRIVATE src)
  add_test(NAME settle_queue COMMAND test_settle_queue)
  # runs its own PipeWire daemon, kills and restarts it; skips without one
  add_executable(test_audio_sink tests/test_audio_sink.cpp src/capture/audio_sink.cpp src/session/runtime_files.cpp
    src/util/rt_priority.cpp)
  target_link_libraries(test_audio_sink PRIVATE urdp_core PkgConfig::DEPS Threads::Threads)
  add_test(NAME audio_sink COMMAND test_audio_sink)
  add_executable(test_runtime_files tests/test_runtime_files.cpp src/session/runtime_files.cpp)
  target_link_libraries(test_runtime_files PRIVATE urdp_core)
  add_test(NAME runtime_files COMMAND test_runtime_files)
  add_executable(test_session_procs tests/test_session_procs.cpp src/session/session_procs.cpp)
  target_link_libraries(test_session_procs PRIVATE urdp_core)
  add_test(NAME session_procs COMMAND test_session_procs)
  set_tests_properties(audio_sink PROPERTIES SKIP_RETURN_CODE 77)
  # the host's rtkit on the system bus; skips without one
  add_executable(test_rt_priority tests/test_rt_priority.cpp src/util/rt_priority.cpp)
  target_link_libraries(test_rt_priority PRIVATE urdp_core PkgConfig::DEPS Threads::Threads)
  add_test(NAME rt_priority COMMAND test_rt_priority)
  set_tests_properties(rt_priority PROPERTIES SKIP_RETURN_CODE 77)
  # runs its own dbus-daemon (GTestDBus), skips without one
  add_executable(test_session_manager tests/test_session_manager.cpp src/session/session_manager.cpp)
  target_link_libraries(test_session_manager PRIVATE urdp_core PkgConfig::DEPS Threads::Threads)
  add_test(NAME session_manager COMMAND test_session_manager)
  # two dbus-daemons of its own (GTestDBus), skips without one
  add_executable(test_bus_forward tests/test_bus_forward.cpp src/session/bus_forward.cpp)
  target_link_libraries(test_bus_forward PRIVATE urdp_core PkgConfig::DEPS Threads::Threads)
  add_test(NAME bus_forward COMMAND test_bus_forward)
  set_tests_properties(bus_forward PROPERTIES SKIP_RETURN_CODE 77)
  # the colors of the H.264 stream through the real encoder; skips without an
  # NVIDIA GPU or ffmpeg
  add_executable(test_nvenc_color tests/test_nvenc_color.cpp src/encode/nvenc_gl.cpp src/encode/avc444_split_gl.cpp
                 src/capture/egl_context.cpp)
  target_link_libraries(test_nvenc_color PRIVATE urdp_core PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
  add_test(NAME nvenc_color COMMAND test_nvenc_color)
  set_tests_properties(nvenc_color PROPERTIES SKIP_RETURN_CODE 77)
  # NVENC's video memory: one CUDA context for the process's sessions, its
  # limits down; skips without NVENC or nvidia-smi
  add_executable(test_nvenc_memory tests/test_nvenc_memory.cpp src/encode/nvenc_gl.cpp src/encode/avc444_split_gl.cpp
                 src/capture/egl_context.cpp)
  target_link_libraries(test_nvenc_memory PRIVATE urdp_core PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(test_nvenc_memory PRIVATE tests)
  add_test(NAME nvenc_memory COMMAND test_nvenc_memory)
  set_tests_properties(nvenc_memory PROPERTIES SKIP_RETURN_CODE 77)
  # AVC444: the split shader against the reference, and each encoder's
  # views (NVENC, x264, OpenH264) combined; skips without a GPU, ffmpeg or
  # any of the encoders
  add_executable(test_avc444_encoders tests/test_avc444_encoders.cpp src/encode/nvenc_gl.cpp
                 src/encode/software_gl.cpp src/encode/x264_codec.cpp src/encode/openh264_codec.cpp
                 src/encode/avc444_split_gl.cpp src/capture/egl_context.cpp)
  target_link_libraries(test_avc444_encoders PRIVATE ${URDP_MPP_LIB} urdp_core PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(test_avc444_encoders PRIVATE tests 3rdparty/x264 3rdparty/openh264)
  add_test(NAME avc444_encoders COMMAND test_avc444_encoders)
  set_tests_properties(avc444_encoders PROPERTIES SKIP_RETURN_CODE 77)
  # the software encoders and the encoder choice; skips without a GPU (GL),
  # ffmpeg or a codec library (each codec's checks skip without its own)
  add_executable(test_software_gl tests/test_software_gl.cpp src/encode/software_gl.cpp src/encode/x264_codec.cpp
                 src/encode/openh264_codec.cpp src/encode/encoder_factory.cpp
                 src/encode/nvenc_gl.cpp src/encode/avc444_split_gl.cpp src/capture/egl_context.cpp)
  target_link_libraries(test_software_gl PRIVATE ${URDP_MPP_LIB} urdp_core PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(test_software_gl PRIVATE tests 3rdparty/x264 3rdparty/openh264)
  add_test(NAME software_gl COMMAND test_software_gl)
  set_tests_properties(software_gl PROPERTIES SKIP_RETURN_CODE 77)
  # the bitrate cap (EncoderConfig::max_bitrate) through each encoder; skips without
  # a GPU or any encoder
  add_executable(test_bitrate_cap tests/test_bitrate_cap.cpp src/encode/software_gl.cpp src/encode/x264_codec.cpp
                 src/encode/openh264_codec.cpp src/encode/encoder_factory.cpp
                 src/encode/nvenc_gl.cpp src/encode/avc444_split_gl.cpp src/capture/egl_context.cpp)
  target_link_libraries(test_bitrate_cap PRIVATE ${URDP_MPP_LIB} urdp_core PkgConfig::DEPS Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(test_bitrate_cap PRIVATE tests 3rdparty/x264 3rdparty/openh264)
  add_test(NAME bitrate_cap COMMAND test_bitrate_cap)
  # the integration tests' picture reader fails instead of hanging without a dump
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    add_test(NAME main_view COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/lib/main_view_test.sh)
  endif()
  set_tests_properties(bitrate_cap PROPERTIES SKIP_RETURN_CODE 77)
  # sanitizer builds (tests/fuzz/README.md): leaks in system libraries
  # are suppressed one by one, ours fail the test
  get_property(_urdp_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${_urdp_tests} PROPERTIES ENVIRONMENT
    "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/sanitizers/lsan.supp:print_suppressions=0;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
  # the GBM backend's leak is seen through gbm_create_device only with the
  # slow unwinder (the driver library is unloaded by then)
  set_tests_properties(dmabuf_sync PROPERTIES ENVIRONMENT
    "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/sanitizers/lsan.supp:print_suppressions=0;ASAN_OPTIONS=fast_unwind_on_malloc=0")
endif()

# the motion test application (tools/verification/judder/README.md)
add_subdirectory(tools/verification/judder)

# libFuzzer targets (clang; tests/fuzz/README.md)
option(URDP_FUZZ "Build the libFuzzer targets" OFF)
if(URDP_FUZZ)
  foreach(f clip_bridge clip_formats qoe_stats)
    add_executable(fuzz_${f} tests/fuzz/fuzz_${f}.cpp)
    target_link_libraries(fuzz_${f} PRIVATE urdp_core)
    target_link_options(fuzz_${f} PRIVATE -fsanitize=fuzzer)
  endforeach()
endif()

install(TARGETS unreal-rdp RUNTIME DESTINATION bin)
