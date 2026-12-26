# Replaces plugins/CMakeLists.txt in the OBS sources: the modules BuffrX loads, and no other. The Windows list is `$modules`
# in tools/prepare-runtime.ps1.
cmake_minimum_required(VERSION 3.28...3.30)

set_property(GLOBAL PROPERTY ENABLE_PLUGINS ON)
set_property(GLOBAL APPEND PROPERTY OBS_FEATURES_ENABLED "Core Modules")

add_core_module(image-source)
add_core_module(linux-capture)
add_core_module(linux-pipewire)
add_core_module(linux-pulseaudio)
add_core_module(obs-ffmpeg)
add_core_module(obs-filters)
add_core_module(obs-nvenc)
add_core_module(obs-qsv11)
add_core_module(obs-x264)

set_obs_core_modules()
