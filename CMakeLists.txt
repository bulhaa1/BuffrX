# BuffrX build. Two executables: the engine (console subsystem so its smoke tests can print) and the
# UI shell (windows subsystem, WebView2).
#
# Configure with the pinned toolchain:
#   cmake -S . -B build -G Ninja \
#     -DCMAKE_C_COMPILER=<llvm>/bin/x86_64-w64-mingw32-clang.exe \
#     -DCMAKE_CXX_COMPILER=<llvm>/bin/x86_64-w64-mingw32-clang++.exe \
#     -DCMAKE_SYSTEM_NAME=Windows
# The runtime/ folder (libobs DLLs, import libraries, headers, modules, data) comes from
# tools/prepare-runtime.ps1 and is never edited by hand.

cmake_minimum_required(VERSION 3.20)
project(BuffrX CXX)

option(BUFFRX_TESTS_ONLY "Build native logic checks without OBS or product assets" OFF)

# Resources (the engine manifest) are compiled by the toolchain's own llvm-windres; tools/build.ps1
# passes it as CMAKE_RC_COMPILER.
if(NOT BUFFRX_TESTS_ONLY)
  enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Automatic update download and silent install are enabled by default, including in unsigned builds by user decision.
# Turning the switch off returns the product to check-and-notify; test actual release artifacts with Defender.
option(BUFFRX_AUTO_UPDATE "Download and install updates automatically" ON)
# A tester build for AMD driver resets at game launch (src/engine/launch_quiet.h). Never on in a release.
option(BUFFRX_LAUNCH_QUIET "Pause the buffer for the first minute of every new game on AMD" OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(BUFFRX_RUNTIME "${CMAKE_SOURCE_DIR}/runtime" CACHE PATH "Staged OBS runtime (bin, data, modules, lib)")
if(NOT BUFFRX_TESTS_ONLY AND NOT EXISTS "${BUFFRX_RUNTIME}/bin/64bit/obs.dll")
  message(FATAL_ERROR "runtime/ is not staged. Run tools/prepare-runtime.ps1 first.")
endif()

add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-unused-parameter;-O2;-g>")
if(WIN32)
  add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(NOT BUFFRX_TESTS_ONLY)
  message(FATAL_ERROR "Only the logic checks build on Linux so far: configure with -DBUFFRX_TESTS_ONLY=ON.")
endif()

set(BUFFRX_SHARED_SOURCES
  src/shared/json.h
  src/shared/log.h
  src/shared/pipe.h
)
# What the shared code asks of the system, once per system: files and clocks, web requests, hashes, child processes, window lists.
# src/engine keeps the rules, src/platform/<system> the calls.
set(BUFFRX_PLATFORM_UNITS fs capture_enum gpu child_process clean_restart crash_log https_upload process_tuning processes import_places ring_disk sha256 update_http update_installer)
if(WIN32)
  list(TRANSFORM BUFFRX_PLATFORM_UNITS PREPEND "src/platform/win/" OUTPUT_VARIABLE BUFFRX_PLATFORM_SOURCES)
  list(TRANSFORM BUFFRX_PLATFORM_SOURCES APPEND ".cpp")
  list(APPEND BUFFRX_PLATFORM_SOURCES src/engine/platform.cpp)
  # The engine only: the tests are built without libobs and FFmpeg.
  set(BUFFRX_ENGINE_UNITS app_loop audio_sessions audio_watch displays encode_image hook_files machine_facts media_card pad_reader play_sound
    process_audio_worker program_icon rec_mark sleep_patch toast)
  list(TRANSFORM BUFFRX_ENGINE_UNITS PREPEND "src/platform/win/" OUTPUT_VARIABLE BUFFRX_ENGINE_PLATFORM_SOURCES)
  list(TRANSFORM BUFFRX_ENGINE_PLATFORM_SOURCES APPEND ".cpp")
else()
  list(TRANSFORM BUFFRX_PLATFORM_UNITS PREPEND "src/platform/linux/" OUTPUT_VARIABLE BUFFRX_PLATFORM_SOURCES)
  list(TRANSFORM BUFFRX_PLATFORM_SOURCES APPEND ".cpp")
  list(APPEND BUFFRX_PLATFORM_SOURCES src/platform/linux/platform.cpp src/platform/linux/update_package.cpp
    src/platform/linux/wayland_windows.cpp src/platform/linux/game_layer.cpp)
  set(BUFFRX_ENGINE_UNITS app_loop audio_sessions audio_watch displays encode_image hook_files machine_facts media_card pad_reader play_sound
    process_audio_worker program_icon rec_mark sleep_patch toast
    clipboard desktop desktop_bus gnome_keys graphics_display hotkeys hyprland_keys idle_watch kwin_windows picked_screens platform_window pulse pulse_streams sway_keys tray ui_host
    clip_player)
  list(TRANSFORM BUFFRX_ENGINE_UNITS PREPEND "src/platform/linux/" OUTPUT_VARIABLE BUFFRX_ENGINE_PLATFORM_SOURCES)
  list(TRANSFORM BUFFRX_ENGINE_PLATFORM_SOURCES APPEND ".cpp")
endif()

# ---------------------------------------------------------------- interface sources
# The screens, the same on every system; the window they are drawn in is the system's.
set(BUFFRX_UI_SOURCES
  src/engine/ui/ui_audio_diagram.cpp
  src/engine/ui/ui_bridge.cpp
  src/engine/ui/ui_icons.cpp
  src/engine/ui/ui_images.cpp
  src/engine/ui/ui_live.cpp
  src/engine/ui/ui_panel.cpp
  src/engine/ui/ui_parts.cpp
  src/engine/ui/ui_settings.cpp
  src/engine/ui/ui_sounds.cpp
  src/engine/ui/ui_store.cpp
  src/engine/ui/ui_theme.cpp
  src/engine/ui/ui_tray.cpp
  src/engine/ui/ui_widgets.cpp
  src/engine/ui/ui_core.cpp
)

# ---------------------------------------------------------------- engine sources
# Every system's engine is these files; the window and the panel are added below, by the system that has them.
set(BUFFRX_ENGINE_SOURCES
  src/engine/main.cpp
  src/engine/audio_silence.cpp
  src/engine/benchmark.cpp
  src/engine/buffer_watch.cpp
  src/engine/capture_enum.cpp
  src/engine/audio_layout.cpp
  src/engine/audio_routing.cpp
  src/engine/audio_auto.cpp
  src/engine/clip_check.cpp
  src/engine/config.cpp
  src/engine/commands.cpp
  src/engine/encoder_settings.cpp
  src/engine/file_final.cpp
  src/engine/gamepad.cpp
  src/engine/gamepad_poll.cpp
  src/engine/hotkey_chord.cpp
  src/engine/gpu.cpp
  src/engine/import_clips.cpp
  src/engine/library.cpp
  src/engine/library_layout.cpp
  src/engine/anticheat.cpp
  src/engine/library_media.cpp
  src/engine/media.cpp
  ${BUFFRX_ENGINE_PLATFORM_SOURCES}
  src/engine/media_sound.cpp
  src/engine/media_color.cpp
  src/engine/media_export.cpp
  src/engine/media_preview.cpp
  src/engine/media_math.cpp
  src/engine/encoder_choice.cpp
  src/engine/save_filing.cpp
  src/engine/export_job_json.cpp
  src/engine/stitch_plan.cpp
  src/engine/mp4_edit.cpp
  src/engine/obs_host.cpp
  src/engine/obs_host_speed.cpp
  src/engine/speed_check.cpp
  src/engine/speed_probe.cpp
  src/engine/test_encoder.cpp
  src/engine/multi_monitor_layout.cpp
  src/engine/obs_host_capture_recovery.cpp
  src/engine/process_audio_source.cpp
  src/engine/profile_probe.cpp
  src/engine/libobs_guard.cpp
  src/engine/screenshot.cpp
  src/engine/session_store.cpp
  src/engine/share.cpp
  src/engine/share_math.cpp
  src/engine/link.cpp
  src/engine/link_math.cpp
  src/engine/short_link.cpp
  src/engine/update_feed.cpp
  src/engine/update_download.cpp
  src/engine/update_pending.cpp
  src/engine/update_apply.cpp
  src/engine/discord_webhook.cpp
  src/engine/notice.cpp
  src/engine/game_watch.cpp
  src/engine/process_tuning.cpp
  src/engine/ring_output.cpp
  src/engine/obs_host_dedupe.cpp
  src/engine/obs_host_controller.cpp
  src/engine/obs_host_compat.cpp
  src/engine/compat_selftest.cpp
  src/engine/performance.cpp
  src/engine/video_probe.cpp
  src/engine/ui/ui_format.cpp
  ${BUFFRX_PLATFORM_SOURCES}
  ${BUFFRX_SHARED_SOURCES}
)

# ---------------------------------------------------------------- interface library
if(NOT BUFFRX_TESTS_ONLY)
# Dear ImGui (MIT, pinned by tools/bootstrap-toolchain.ps1): the engine's own interface is drawn with
# it, in-process. Third-party code, compiled without our warnings.
set(BUFFRX_IMGUI_ROOT "" CACHE PATH "Dear ImGui sources (work/toolchain/imgui/imgui-<version>)")
if(NOT EXISTS "${BUFFRX_IMGUI_ROOT}/imgui.cpp")
  message(FATAL_ERROR "Dear ImGui is not staged. Run tools/bootstrap-toolchain.ps1 and build through tools/build.ps1.")
endif()
add_library(buffrx-imgui STATIC
  ${BUFFRX_IMGUI_ROOT}/imgui.cpp
  ${BUFFRX_IMGUI_ROOT}/imgui_draw.cpp
  ${BUFFRX_IMGUI_ROOT}/imgui_tables.cpp
  ${BUFFRX_IMGUI_ROOT}/imgui_widgets.cpp
  ${BUFFRX_IMGUI_ROOT}/backends/imgui_impl_win32.cpp
  ${BUFFRX_IMGUI_ROOT}/backends/imgui_impl_dx11.cpp
  ${BUFFRX_IMGUI_ROOT}/misc/cpp/imgui_stdlib.cpp
)
target_include_directories(buffrx-imgui PUBLIC "${BUFFRX_IMGUI_ROOT}")
target_compile_definitions(buffrx-imgui PUBLIC IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
target_compile_options(buffrx-imgui PRIVATE -w)
target_link_libraries(buffrx-imgui PUBLIC d3d11 dxgi dcomp d3dcompiler dwmapi imm32 user32 gdi32)

# ---------------------------------------------------------------- engine
add_executable(buffrx-engine
  ${BUFFRX_ENGINE_SOURCES}
  src/engine/engine.rc
  ${BUFFRX_UI_SOURCES}
  src/engine/ui/ui_host.cpp
  src/engine/ui/web_clip.cpp
)

target_include_directories(buffrx-engine PRIVATE
  "${BUFFRX_RUNTIME}/include"
  "${BUFFRX_RUNTIME}/include/libobs"
  "${BUFFRX_RUNTIME}/include/ffmpeg"
  "${BUFFRX_WEBVIEW2_INCLUDE}"
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/src-tauri/icons"
)
target_link_directories(buffrx-engine PRIVATE "${BUFFRX_RUNTIME}/lib")
# The MinGW C++ runtime is shipped beside the binaries (libc++.dll, libunwind.dll), the way every
# other native build of this toolchain does it. Everything else stays dynamic as intended: obs.dll is
# loaded from bin/64bit, and the system DLLs are part of Windows.
target_link_libraries(buffrx-engine PRIVATE
  obs
  buffrx-imgui
  avformat avcodec avutil swscale avfilter
  user32 gdi32 shell32 advapi32 ole32 oleaut32 uuid comdlg32 shlwapi windowscodecs psapi wtsapi32 dxgi mmdevapi
  d2d1 dwrite winmm crypt32 winhttp bcrypt wintrust version avrt iphlpapi hid cfgmgr32
)
# The engine is a console binary on purpose: --capture-smoke-test and --package-smoke-test print
# machine-readable results, and the launcher starts it with CREATE_NO_WINDOW so no console flashes.
target_compile_definitions(buffrx-engine PRIVATE BUFFRX_ENGINE=1)
# The build switch behind update_policy.h: disabling it returns the build to check-and-notify.
if(BUFFRX_AUTO_UPDATE)
  target_compile_definitions(buffrx-engine PRIVATE BUFFRX_AUTO_UPDATE=1)
endif()
if(BUFFRX_LAUNCH_QUIET)
  target_compile_definitions(buffrx-engine PRIVATE BUFFRX_LAUNCH_QUIET=1)
endif()

# ---------------------------------------------------------------- measurement tools
# Not part of the package: build.ps1 leaves anything named buffrx-*-tool.exe out of the staging step.
# The present loop is the honest substitute for a game when measuring FPS overhead (see
# docs/measurement.md).
add_executable(buffrx-present-loop src/tools/present_loop.cpp)
target_link_libraries(buffrx-present-loop PRIVATE d3d11 dxgi user32)
endif()

# ---------------------------------------------------------------- tests
# The pure logic only: config, JSON, hotkey chords and library guards. No libobs, no GPU, no window,
# so this target runs anywhere and guards the units a refactor is most likely to break.
set(BUFFRX_TEST_SOURCES
  src/engine/ui/ui_format.cpp
  src/engine/ui/ui_icons.cpp
  src/engine/benchmark.cpp
  src/engine/buffer_watch.cpp
  src/engine/capture_enum.cpp
  src/engine/audio_layout.cpp
  src/engine/audio_routing.cpp
  src/engine/audio_auto.cpp
  src/engine/clip_check.cpp
  src/engine/config.cpp
  src/engine/encoder_settings.cpp
  src/engine/file_final.cpp
  src/engine/gamepad.cpp
  src/engine/hotkey_chord.cpp
  src/engine/gpu.cpp
  src/engine/import_clips.cpp
  src/engine/library.cpp
  src/engine/library_layout.cpp
  src/engine/anticheat.cpp
  src/engine/media_math.cpp
  src/engine/encoder_choice.cpp
  src/engine/save_filing.cpp
  src/engine/export_job_json.cpp
  src/engine/stitch_plan.cpp
  src/engine/mp4_edit.cpp
  src/engine/session_store.cpp
  src/engine/share_math.cpp
  src/engine/link.cpp
  src/engine/link_math.cpp
  src/engine/short_link.cpp
  src/engine/notice.cpp
  src/engine/game_watch.cpp
  src/engine/process_tuning.cpp
  src/engine/performance.cpp
  src/engine/update_feed.cpp
  src/engine/update_download.cpp
  src/engine/update_pending.cpp
  src/engine/update_apply.cpp
  tests/test_support.cpp
  tests/link_secret_tests.cpp
  tests/ring_save_tests.cpp
  tests/save_publish_tests.cpp
  tests/audio_settings_tests.cpp
  tests/audio_source_tests.cpp
  tests/audio_watch_tests.cpp
  tests/audio_auto_tests.cpp
  ${BUFFRX_PLATFORM_SOURCES}
  ${BUFFRX_SHARED_SOURCES}
)
add_executable(buffrx-tests tests/engine_tests.cpp ${BUFFRX_TEST_SOURCES})
if(WIN32)
  target_sources(buffrx-tests PRIVATE src/platform/win/toast.cpp src/platform/win/play_sound.cpp)  # the card draws itself here; on Linux the desktop does
endif()
target_include_directories(buffrx-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
# The tests read ui/src/themes.css to hold the editor page to the engine's theme table.
target_compile_definitions(buffrx-tests PRIVATE BUFFRX_SOURCE_DIR="${CMAKE_SOURCE_DIR}" BUFFRX_TEST_HOOKS)
if(WIN32)
  target_link_libraries(buffrx-tests PRIVATE user32 gdi32 shell32 advapi32 ole32 comdlg32 wtsapi32 dxgi d2d1 dwrite winmm crypt32 bcrypt winhttp iphlpapi)
else()
  find_package(Threads REQUIRED)
  find_package(CURL REQUIRED)
  find_package(GnuTLS REQUIRED)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(BUFFRX_X11 REQUIRED IMPORTED_TARGET xcb xcb-randr xcb-res)
  target_link_libraries(buffrx-tests PRIVATE CURL::libcurl GnuTLS::GnuTLS Threads::Threads PkgConfig::BUFFRX_X11 wayland-client)
endif()

# The display-replan decisions run without libobs, a GPU or a window.
add_executable(buffrx-display-tests tests/display_replan_tests.cpp)
target_include_directories(buffrx-display-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")

# The stitched all-displays layout: sizing, the fit to a canvas and the replan rule. Pure logic.
add_executable(buffrx-multi-monitor-tests tests/multi_monitor_tests.cpp src/engine/multi_monitor_layout.cpp)
target_include_directories(buffrx-multi-monitor-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")

# The native panel's present recovery is pure logic on a simulated clock: a deferred frame's retry and its spent re-arms, the hold on
# ordinary causes while a retry is owed, the device rebuild budget and the test faults. No window, no GPU, no libobs.
# tools/ui-idle-probe.ps1 checks the same rules on a private engine.
add_executable(buffrx-ui-present-tests tests/ui_present_tests.cpp)
target_include_directories(buffrx-ui-present-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")

# The canvas/output shape rule (plan_canvas) is pure math and needs no libobs, GPU or window.
add_executable(buffrx-canvas-tests tests/canvas_shape_tests.cpp)
target_include_directories(buffrx-canvas-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")

# ---------------------------------------------------------------- audio session / process capture tests
if(NOT BUFFRX_TESTS_ONLY)
# Test-only, never packaged: a quiet WASAPI renderer, the watcher against it, and the native source
# against it. `audio_watch_tests.cpp` is the pure grace rule and rides in buffrx-tests above.
add_executable(buffrx-audio-fixture tests/audio_fixture.cpp)
target_link_libraries(buffrx-audio-fixture PRIVATE ole32 mmdevapi user32)

# Feasibility spike, never packaged: process-loopback EXCLUDE mode and per-session peak meters.
add_executable(buffrx-audio-exclude-spike src/tools/audio_exclude_spike.cpp)
target_link_libraries(buffrx-audio-exclude-spike PRIVATE ole32 mmdevapi user32 advapi32)

add_executable(buffrx-audio-watch-tests tests/audio_watch_live_tests.cpp src/platform/win/audio_watch.cpp)
target_include_directories(buffrx-audio-watch-tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(buffrx-audio-watch-tests PRIVATE ole32 mmdevapi user32 advapi32)

add_executable(buffrx-process-audio-tests tests/process_audio_tests.cpp src/engine/process_audio_source.cpp
  src/platform/win/process_audio_worker.cpp src/platform/win/fs.cpp)
target_include_directories(buffrx-process-audio-tests PRIVATE
  "${BUFFRX_RUNTIME}/include"
  "${BUFFRX_RUNTIME}/include/libobs"
  "${CMAKE_SOURCE_DIR}/src"
)
# The lane test resets video, as the product does, so it names the graphics module by its full path the way
# the engine does.
target_compile_definitions(buffrx-process-audio-tests PRIVATE BUFFRX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_directories(buffrx-process-audio-tests PRIVATE "${BUFFRX_RUNTIME}/lib")
target_link_libraries(buffrx-process-audio-tests PRIVATE obs ole32 mmdevapi user32 advapi32 avrt shell32 bcrypt)

# Issue #29: synthetic stereo channel test for the microphone Force Mono source flag in a private libobs
# session. It has no live audio/capture devices or media files; the only canvas reset creates libobs's
# main audio mix. The configure-time source check ties the test's flag transition to apply_mic_filters.
set(BUFFRX_MIC_MONO_WIRING_OK 0)
file(READ "${CMAKE_SOURCE_DIR}/src/engine/obs_host.cpp" BUFFRX_OBS_HOST_SOURCE)
string(REGEX REPLACE "[ \t\r\n]+" "" BUFFRX_OBS_HOST_COMPACT "${BUFFRX_OBS_HOST_SOURCE}")
string(FIND "${BUFFRX_OBS_HOST_COMPACT}"
  "constuint32_tflags=obs_source_get_flags(mic_);constuint32_twanted=config.mic_mono?(flags|OBS_SOURCE_FLAG_FORCE_MONO):(flags&~static_cast<uint32_t>(OBS_SOURCE_FLAG_FORCE_MONO));if(wanted!=flags)obs_source_set_flags(mic_,wanted);"
  BUFFRX_MIC_MONO_WIRING_AT)
if(NOT BUFFRX_MIC_MONO_WIRING_AT EQUAL -1)
  set(BUFFRX_MIC_MONO_WIRING_OK 1)
endif()
add_executable(buffrx-mic-mono-tests tests/mic_mono_tests.cpp)
target_include_directories(buffrx-mic-mono-tests PRIVATE
  "${BUFFRX_RUNTIME}/include"
  "${BUFFRX_RUNTIME}/include/libobs"
)
target_compile_definitions(buffrx-mic-mono-tests PRIVATE
  BUFFRX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  BUFFRX_MIC_MONO_WIRING_OK=${BUFFRX_MIC_MONO_WIRING_OK}
)
target_link_directories(buffrx-mic-mono-tests PRIVATE "${BUFFRX_RUNTIME}/lib")
target_link_libraries(buffrx-mic-mono-tests PRIVATE obs)

# HDR thumbnail conversion through real swscale: in-memory frames, FFmpeg runtime headers/import libs.
add_executable(buffrx-hdr-thumbnail-tests tests/hdr_thumbnail_main.cpp src/engine/media_color.cpp)
target_include_directories(buffrx-hdr-thumbnail-tests PRIVATE
  "${BUFFRX_RUNTIME}/include/ffmpeg"
  "${CMAKE_SOURCE_DIR}/src"
)
target_link_directories(buffrx-hdr-thumbnail-tests PRIVATE "${BUFFRX_RUNTIME}/lib")
target_link_libraries(buffrx-hdr-thumbnail-tests PRIVATE avutil swscale)
endif()

enable_testing()
set(BUFFRX_CHECKS buffrx-tests buffrx-display-tests buffrx-multi-monitor-tests buffrx-ui-present-tests buffrx-canvas-tests)
foreach(check IN LISTS BUFFRX_CHECKS)
  add_test(NAME ${check} COMMAND ${check})
  set_tests_properties(${check} PROPERTIES TIMEOUT 180)
  # Tests-only binaries can run without copying toolchain DLLs into a staged runtime.
  if(BUFFRX_TESTS_ONLY AND WIN32)
    target_link_options(${check} PRIVATE -static)
  endif()
endforeach()

# ---------------------------------------------------------------- Linux recording probe
# Records with the libobs that tools/linux/build-runtime.sh built. Never packaged.
set(BUFFRX_LINUX_RUNTIME "" CACHE PATH "Prefix made by tools/linux/build-runtime.sh")
if(BUFFRX_LINUX_RUNTIME)
  add_executable(buffrx-record-probe src/tools/linux_record_probe.cpp src/platform/linux/graphics_display.cpp)
  target_include_directories(buffrx-record-probe SYSTEM PRIVATE "${BUFFRX_LINUX_RUNTIME}/include/obs")
  target_link_libraries(buffrx-record-probe PRIVATE "${BUFFRX_LINUX_RUNTIME}/lib/libobs.so" X11 wayland-client)
  # libobs starts obs-ffmpeg-mux from the folder of the program that uses it.
  set_target_properties(buffrx-record-probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${BUFFRX_LINUX_RUNTIME}/bin"
    BUILD_RPATH "${BUFFRX_LINUX_RUNTIME}/lib")

  # Dear ImGui and SDL3 (static), both pinned by tools/linux/build-interface.sh.
  find_package(SDL3 REQUIRED CONFIG COMPONENTS SDL3-static PATHS "${BUFFRX_LINUX_RUNTIME}" NO_DEFAULT_PATH)
  set(BUFFRX_IMGUI_ROOT "${BUFFRX_LINUX_RUNTIME}/imgui")
  add_library(buffrx-imgui STATIC
    ${BUFFRX_IMGUI_ROOT}/imgui.cpp
    ${BUFFRX_IMGUI_ROOT}/imgui_draw.cpp
    ${BUFFRX_IMGUI_ROOT}/imgui_tables.cpp
    ${BUFFRX_IMGUI_ROOT}/imgui_widgets.cpp
    ${BUFFRX_IMGUI_ROOT}/backends/imgui_impl_sdl3.cpp
    ${BUFFRX_IMGUI_ROOT}/backends/imgui_impl_sdlrenderer3.cpp
    ${BUFFRX_IMGUI_ROOT}/misc/cpp/imgui_stdlib.cpp)
  target_include_directories(buffrx-imgui SYSTEM PUBLIC "${BUFFRX_IMGUI_ROOT}")
  target_compile_options(buffrx-imgui PRIVATE -w)
  target_link_libraries(buffrx-imgui PUBLIC SDL3::SDL3-static)

  # The engine itself.
  pkg_check_modules(BUFFRX_DESKTOP REQUIRED IMPORTED_TARGET gio-unix-2.0 libpulse libpulse-simple libva x11 xrandr wayland-client)
  add_executable(buffrx-engine ${BUFFRX_ENGINE_SOURCES} ${BUFFRX_UI_SOURCES})
  target_include_directories(buffrx-engine PRIVATE "${CMAKE_SOURCE_DIR}/src")
  target_include_directories(buffrx-engine SYSTEM PRIVATE "${BUFFRX_LINUX_RUNTIME}/include/obs" "${BUFFRX_LINUX_RUNTIME}/include")
  target_compile_definitions(buffrx-engine PRIVATE BUFFRX_ENGINE=1)
  if(BUFFRX_AUTO_UPDATE)
    target_compile_definitions(buffrx-engine PRIVATE BUFFRX_AUTO_UPDATE=1)
  endif()
  target_link_directories(buffrx-engine PRIVATE "${BUFFRX_LINUX_RUNTIME}/lib")
  target_link_libraries(buffrx-engine PRIVATE "${BUFFRX_LINUX_RUNTIME}/lib/libobs.so" buffrx-imgui avformat avcodec avutil swscale avfilter
    PkgConfig::BUFFRX_DESKTOP PkgConfig::BUFFRX_X11 CURL::libcurl GnuTLS::GnuTLS Threads::Threads)
  set_target_properties(buffrx-engine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${BUFFRX_LINUX_RUNTIME}/bin"
    BUILD_RPATH "${BUFFRX_LINUX_RUNTIME}/lib")
endif()

if(BUFFRX_TESTS_ONLY)
  return()
endif()

# The mutation harness (N4): the same units, fed mutated bytes. Test-only, never packaged.
add_executable(buffrx-fuzz tests/buffrx_fuzz.cpp ${BUFFRX_TEST_SOURCES})
target_include_directories(buffrx-fuzz PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(buffrx-fuzz PRIVATE BUFFRX_SOURCE_DIR="${CMAKE_SOURCE_DIR}" BUFFRX_TEST_HOOKS)
target_link_libraries(buffrx-fuzz PRIVATE user32 gdi32 shell32 advapi32 ole32 comdlg32 wtsapi32 dxgi d2d1 dwrite winmm crypt32 bcrypt winhttp iphlpapi)

# ---------------------------------------------------------------- launcher stubs
# The package entry: tools/package.ps1 copies it to the package root as BuffrX.exe. It checks the package and
# starts bin/64bit/buffrx-engine.exe --show.
add_executable(buffrx-launcher src/launcher/main.cpp src/platform/win/fs.cpp src/launcher/launcher.rc)
# The entry is opened from Explorer and from the registry's Run key, where no console exists to inherit: a
# console-subsystem entry gets a new console window of its own, which is the flash at launch. It has nothing
# to print (its WinMain reports through MessageBox), so it is a GUI binary.
set_target_properties(buffrx-launcher PROPERTIES WIN32_EXECUTABLE TRUE)
target_include_directories(buffrx-launcher PRIVATE src-tauri/icons)
# The icon is a binary the resource compiler reads through the .rc; without this a new icon.ico never reached the exes.
set_source_files_properties(src/engine/engine.rc src/launcher/launcher.rc PROPERTIES OBJECT_DEPENDS
  "${CMAKE_SOURCE_DIR}/src-tauri/icons/icon.ico;${CMAKE_SOURCE_DIR}/src/launcher/launcher.manifest;${CMAKE_SOURCE_DIR}/src/version.h;${CMAKE_SOURCE_DIR}/CMakeLists.txt")
target_link_libraries(buffrx-launcher PRIVATE user32 shell32 bcrypt)
# It runs from the package root, where libc++.dll and libunwind.dll are not (they sit in bin\64bit beside
# the engine), so its C++ runtime is linked in. Only here: it links no libobs (the -static trap in
# AGENTS.md is the engine's).
target_link_options(buffrx-launcher PRIVATE -static)





