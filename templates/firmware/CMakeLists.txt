cmake_minimum_required(VERSION 3.20)
project(SaturnFirmware LANGUAGES C CXX)
include(saturnllr/cmake/SaturnTitle.cmake)
saturnllr_add_title(MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/title.json")
