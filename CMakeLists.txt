cmake_minimum_required(VERSION 3.16)
project(saturnllr LANGUAGES C CXX)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/sh2-recomp-core/CMakeLists.txt")
    message(FATAL_ERROR "Initialize the sh2-recomp-core submodule before configuring saturnllr.")
endif()

add_subdirectory(external/sh2-recomp-core)
add_library(saturnllr_machine STATIC
    engine/machine.c engine/cd_block.c engine/scu.c engine/vdp1.c engine/vdp2.c)
add_library(saturnllr::machine ALIAS saturnllr_machine)
target_compile_features(saturnllr_machine PUBLIC c_std_11)
target_include_directories(saturnllr_machine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(saturnllr_machine PUBLIC sh2-recomp-core::core)

add_library(saturnllr_disc STATIC engine/disc.cpp)
add_library(saturnllr::disc ALIAS saturnllr_disc)
target_compile_features(saturnllr_disc PUBLIC cxx_std_17)
target_include_directories(saturnllr_disc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

option(SATURNLLR_SH2_INTERPRETER "Use the portable SH-2 interpreter for the firmware probe" OFF)
set(SATURNLLR_BIOS "" CACHE FILEPATH "Path to an owned 512 KiB Saturn BIOS image")
if(SATURNLLR_SH2_INTERPRETER)
    target_compile_definitions(saturnllr_machine PRIVATE SATURNLLR_SH2_INTERPRETER)
    target_link_libraries(saturnllr_machine PRIVATE sh2-recomp-core::interpreter)
endif()

if(SATURNLLR_SH2_INTERPRETER OR SATURNLLR_BIOS)
    add_executable(saturn-bios runner/bios.c)
    target_link_libraries(saturn-bios PRIVATE saturnllr::machine saturnllr::disc)
    if(SATURNLLR_SH2_INTERPRETER)
        target_compile_definitions(saturn-bios PRIVATE SATURNLLR_SH2_INTERPRETER)
    else()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SATURNLLR_BIOS}")
        file(SHA256 "${SATURNLLR_BIOS}" bios_sha256)
        if(bios_sha256 STREQUAL "96e106f740ab448cf89f0dd49dfbac7fe5391cb6bd6e14ad5e3061c13330266f")
            target_compile_definitions(saturn-bios PRIVATE SATURNLLR_BIOS_MPR17933)
        endif()
        set(firmware_catalog "${CMAKE_CURRENT_BINARY_DIR}/private/firmware.c")
        add_custom_command(OUTPUT "${firmware_catalog}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/private"
            COMMAND sh2_aot "${SATURNLLR_BIOS}" "${firmware_catalog}" saturn_firmware
            DEPENDS sh2_aot "${SATURNLLR_BIOS}"
            VERBATIM)
        target_sources(saturn-bios PRIVATE "${firmware_catalog}")
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(external/sh2-recomp-core/tests sh2-tests)
    add_executable(saturn-reset-test tests/reset.c)
    target_link_libraries(saturn-reset-test PRIVATE saturnllr::machine)
    add_test(NAME saturn_reset COMMAND saturn-reset-test)
    add_executable(saturn-board-test tests/board.c)
    target_include_directories(saturn-board-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/engine")
    target_link_libraries(saturn-board-test PRIVATE saturnllr::machine)
    add_test(NAME saturn_board COMMAND saturn-board-test)
endif()
