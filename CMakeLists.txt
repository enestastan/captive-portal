# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Load sdkconfig.defaults.local (gitignored) on top of sdkconfig.defaults if present.
# This is where per-machine secrets live.
# Name sdkconfig.defaults explicitly: IDF only falls back to it when
# SDKCONFIG_DEFAULTS is unset, so appending alone would silently drop it.
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
if(EXISTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(captive-portal)