cmake_minimum_required(VERSION 3.16)
project(saturnllr LANGUAGES C CXX)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/sh2-recomp-core/CMakeLists.txt" OR
   NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/m68k-recomp-core/runtime/m68k_step.h")
    message(FATAL_ERROR "Initialize the SH-2 and 68000 core submodules before configuring saturnllr.")
endif()

add_subdirectory(external/sh2-recomp-core)
add_subdirectory(external/m68k-recomp-core)
add_library(saturnllr_machine STATIC
    engine/machine.c engine/cd_block.c engine/scsp.c engine/scsp_voice.c engine/scu.c engine/smpc.c
    engine/vdp1.c engine/vdp2.c engine/vdp2_render.c)
add_library(saturnllr::machine ALIAS saturnllr_machine)
target_compile_features(saturnllr_machine PUBLIC c_std_11)
target_include_directories(saturnllr_machine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(saturnllr_machine PUBLIC sh2-recomp-core::core m68k_step_runtime)
if(NOT WIN32)
    target_link_libraries(saturnllr_machine PRIVATE m)
endif()

add_library(saturnllr_disc STATIC engine/disc.cpp)
add_library(saturnllr::disc ALIAS saturnllr_disc)
target_compile_features(saturnllr_disc PUBLIC cxx_std_17)
target_include_directories(saturnllr_disc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

option(SATURNLLR_SH2_INTERPRETER "Use the portable SH-2 interpreter for the firmware probe" OFF)
set(SATURNLLR_BIOS "" CACHE FILEPATH "Path to an owned 512 KiB Saturn BIOS image")
set(SATURNLLR_BIOS_RAM_IMAGE "" CACHE FILEPATH "Private MPR-17933 work RAM image from 0x06026000")
set(SATURNLLR_BIOS_LATE_IMAGE "" CACHE FILEPATH "Private MPR-17933 work RAM image from 0x060f0000")
set(SATURNLLR_SOUND_IMAGE "" CACHE FILEPATH "Private 68000 sound program uploaded by the BIOS")
set(SATURNLLR_M68K_STEP_RECOMP "" CACHE FILEPATH "Path to the shared explicit-PC 68000 generator")
if(SATURNLLR_SH2_INTERPRETER)
    target_compile_definitions(saturnllr_machine PRIVATE SATURNLLR_SH2_INTERPRETER)
    target_link_libraries(saturnllr_machine PRIVATE sh2-recomp-core::interpreter)
endif()

function(saturn_bios_catalog name image base)
    set(catalog "${CMAKE_CURRENT_BINARY_DIR}/private/${name}.c")
    add_custom_command(OUTPUT "${catalog}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/private"
        COMMAND sh2_aot "${image}" "${catalog}.tmp" "${name}" "${base}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${catalog}.tmp" "${catalog}"
        COMMAND "${CMAKE_COMMAND}" -E remove -f "${catalog}.tmp"
        DEPENDS sh2_aot "${image}"
        VERBATIM)
    target_sources(saturn-bios PRIVATE "${catalog}")
endfunction()

if(SATURNLLR_SH2_INTERPRETER OR SATURNLLR_BIOS)
    add_executable(saturn-bios runner/bios.c)
    target_link_libraries(saturn-bios PRIVATE saturnllr::machine saturnllr::disc)
    if(SATURNLLR_SOUND_IMAGE)
        if(NOT EXISTS "${SATURNLLR_M68K_STEP_RECOMP}")
            message(FATAL_ERROR "Set SATURNLLR_M68K_STEP_RECOMP to generate the sound program catalog.")
        endif()
        set(sound_dir "${CMAKE_CURRENT_BINARY_DIR}/private/sound")
        set(sound_generated "${sound_dir}/saturn_sound_module.c")
        foreach(part RANGE 0 31)
            if(part LESS 10)
                set(part "0${part}")
            endif()
            list(APPEND sound_generated "${sound_dir}/saturn_sound_part${part}.c")
        endforeach()
        add_custom_command(OUTPUT ${sound_generated}
            BYPRODUCTS "${sound_dir}/saturn_sound.h" "${sound_dir}/saturn_sound_coverage.csv"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${sound_dir}"
            COMMAND "${SATURNLLR_M68K_STEP_RECOMP}" "${SATURNLLR_SOUND_IMAGE}" "${sound_dir}"
                saturn_sound 0 --all
            DEPENDS "${SATURNLLR_M68K_STEP_RECOMP}" "${SATURNLLR_SOUND_IMAGE}"
            VERBATIM)
        target_sources(saturn-bios PRIVATE ${sound_generated})
        set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_SOUND)
        set_property(SOURCE runner/bios.c APPEND PROPERTY INCLUDE_DIRECTORIES "${sound_dir}")
    endif()
    if(SATURNLLR_SH2_INTERPRETER)
        target_compile_definitions(saturn-bios PRIVATE SATURNLLR_SH2_INTERPRETER)
    else()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SATURNLLR_BIOS}")
        file(SHA256 "${SATURNLLR_BIOS}" bios_sha256)
        if(bios_sha256 STREQUAL "96e106f740ab448cf89f0dd49dfbac7fe5391cb6bd6e14ad5e3061c13330266f")
            target_compile_definitions(saturn-bios PRIVATE SATURNLLR_BIOS_MPR17933)
        endif()
        saturn_bios_catalog(saturn_firmware "${SATURNLLR_BIOS}" 0)
        if(SATURNLLR_BIOS_RAM_IMAGE OR SATURNLLR_BIOS_LATE_IMAGE)
            if(NOT bios_sha256 STREQUAL "96e106f740ab448cf89f0dd49dfbac7fe5391cb6bd6e14ad5e3061c13330266f")
                message(FATAL_ERROR "The BIOS work RAM mapping requires the NTSC-U MPR-17933 image.")
            endif()
        endif()
        if(SATURNLLR_BIOS_RAM_IMAGE)
            saturn_bios_catalog(saturn_firmware_ram "${SATURNLLR_BIOS_RAM_IMAGE}" 0x06026000)
            set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_BIOS_RAM)
        endif()
        if(SATURNLLR_BIOS_LATE_IMAGE)
            saturn_bios_catalog(saturn_firmware_late "${SATURNLLR_BIOS_LATE_IMAGE}" 0x060f0000)
            set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_BIOS_LATE)
        endif()
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(external/sh2-recomp-core/tests sh2-tests)
    add_subdirectory(external/m68k-recomp-core/tests/step m68k-step-tests)
    add_executable(saturn-reset-test tests/reset.c)
    target_link_libraries(saturn-reset-test PRIVATE saturnllr::machine)
    add_test(NAME saturn_reset COMMAND saturn-reset-test)
    add_executable(saturn-board-test tests/board.c)
    target_include_directories(saturn-board-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/engine")
    target_link_libraries(saturn-board-test PRIVATE saturnllr::machine)
    add_test(NAME saturn_board COMMAND saturn-board-test)
endif()
