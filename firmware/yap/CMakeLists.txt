cmake_minimum_required(VERSION 3.5)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# M5GFX 0.3.0 (registry package) includes esp_psram.h but doesn't declare esp_psram as a requirement.
# Make it a common requirement instead of patching the downloaded package.
idf_build_set_property(__COMPONENT_REQUIRES_COMMON esp_psram APPEND)
project(lk_watch)
