# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Ensure `idf.py build` re-runs CMake when version.txt changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/version.txt")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aquarium_esp32)
