# Yap watch simulator: the firmware's UI code (firmware/yap/main) built natively for macOS against M5GFX's SDL panel,
# with thin stand-ins (sim/include, sim/src) for ESP-IDF, FreeRTOS, LiveKit, the audio codec and the network clients.
# Build: firmware/yap/sim/build.sh   (see README.md)
cmake_minimum_required(VERSION 3.21)  # faces.cmake: file(COPY_FILE)
project(yap_sim C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(YAP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(FW_DIR ${YAP_DIR}/main)

# M5GFX: the same copy the ESP-IDF build downloaded (managed_components is created by any idf.py build/reconfigure).
set(M5GFX_DIR ${YAP_DIR}/managed_components/m5stack__m5gfx CACHE PATH "M5GFX source tree")
if(NOT EXISTS ${M5GFX_DIR}/src/M5GFX.h)
  message(FATAL_ERROR "M5GFX not found at ${M5GFX_DIR}.\n"
    "It comes from the ESP component registry: run  tools/idf.sh -C firmware/yap reconfigure  once "
    "(or pass -DM5GFX_DIR=/path/to/M5GFX).")
endif()

# SDL2 (Homebrew: brew install sdl2). sdl2-compat ships a CMake config; fall back to sdl2-config.
find_package(SDL2 CONFIG QUIET)
if(TARGET SDL2::SDL2)
  set(SDL_LIBS SDL2::SDL2)
else()
  find_program(SDL2_CONFIG sdl2-config REQUIRED)
  execute_process(COMMAND ${SDL2_CONFIG} --prefix OUTPUT_VARIABLE SDL_PREFIX OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND ${SDL2_CONFIG} --libs OUTPUT_VARIABLE SDL_LIBS OUTPUT_STRIP_TRAILING_WHITESPACE)
  separate_arguments(SDL_LIBS)
  include_directories(SYSTEM ${SDL_PREFIX}/include)
endif()

# The firmware: every C/C++ file in main/ except the ones that talk to hardware or the network, which sim/src fakes.
# New screens (mode_*.c, ui_*.cpp, ...) are picked up by the glob; a new hardware/network file goes on this list
# and gets a stand-in in sim/src.
file(GLOB FW_SRCS CONFIGURE_DEPENDS ${FW_DIR}/*.c ${FW_DIR}/*.cpp)
set(FW_FAKED board.c media.c audio.c input.c wifi.c stt.c llm.c notes_sync.c)
foreach(f ${FW_FAKED})
  list(REMOVE_ITEM FW_SRCS ${FW_DIR}/${f})
endforeach()

set(M5GFX_SRCS
  ${M5GFX_DIR}/src/M5GFX.cpp
  ${M5GFX_DIR}/src/lgfx/v1/lgfx_v1.cpp
  ${M5GFX_DIR}/src/lgfx/v1/lgfx_v1_panel.cpp
  ${M5GFX_DIR}/src/lgfx/v1/lgfx_v1_touch.cpp
  ${M5GFX_DIR}/src/lgfx/v1/lgfx_v1_platforms.cpp
  ${M5GFX_DIR}/src/lgfx/v1/LGFXBase.cpp
  ${M5GFX_DIR}/src/lgfx/v1/lgfx_fonts.cpp
  ${M5GFX_DIR}/src/lgfx/Fonts/efont/lgfx_efont_cn.c
  ${M5GFX_DIR}/src/lgfx/Fonts/efont/lgfx_efont_ja.c
  ${M5GFX_DIR}/src/lgfx/Fonts/efont/lgfx_efont_kr.c
  ${M5GFX_DIR}/src/lgfx/Fonts/efont/lgfx_efont_tw.c
  ${M5GFX_DIR}/src/lgfx/Fonts/IPA/lgfx_font_japan.c
  ${M5GFX_DIR}/src/lgfx/utility/lgfx_miniz.c
  ${M5GFX_DIR}/src/lgfx/utility/lgfx_pngle.c
  ${M5GFX_DIR}/src/lgfx/utility/lgfx_qoi.c
  ${M5GFX_DIR}/src/lgfx/utility/lgfx_qrcode.c
  ${M5GFX_DIR}/src/lgfx/utility/lgfx_tjpgd.c)

set(SIM_SRCS
  src/freertos.cpp src/idf.cpp src/script.cpp
  src/fake_aai.cpp src/fake_board.cpp src/fake_net.cpp src/fake_livekit.cpp
  src/sim_panel.cpp src/sim_input.cpp src/sim_main.cpp)

add_library(m5gfx_sdl STATIC ${M5GFX_SRCS} ${YAP_DIR}/components/jpegdec/JPEGDEC.cpp)
target_include_directories(m5gfx_sdl PUBLIC ${M5GFX_DIR}/src ${YAP_DIR}/components/jpegdec)
target_compile_definitions(m5gfx_sdl PUBLIC LGFX_SDL)
target_compile_options(m5gfx_sdl PRIVATE -w)
target_link_libraries(m5gfx_sdl PUBLIC ${SDL_LIBS})

# Keenan's faces, as C arrays generated from main/faces/*.jpg (the same script the firmware build uses).
include(${FW_DIR}/faces/faces.cmake)
yap_faces_source(${CMAKE_CURRENT_BINARY_DIR}/yap_faces.c)

add_executable(yap_sim ${FW_SRCS} ${SIM_SRCS} ${CMAKE_CURRENT_BINARY_DIR}/yap_faces.c)
# sim/include first: its headers stand in for ESP-IDF's and shadow M5GFX's Panel_CO5300.hpp.
target_include_directories(yap_sim BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(yap_sim PRIVATE ${FW_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(yap_sim PRIVATE
  SIM_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets"
  SIM_SCENARIO_DIR="${CMAKE_CURRENT_SOURCE_DIR}/scenarios"
  SIM_OUT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/out")
target_compile_options(yap_sim PRIVATE -Wall -Wno-unused-function -Wno-unused-variable -Wno-missing-braces)
target_link_libraries(yap_sim PRIVATE m5gfx_sdl -Wl,-dead_strip)
