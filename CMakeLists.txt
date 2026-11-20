cmake_minimum_required(VERSION 3.16)
project(saturnllr LANGUAGES C CXX)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/sh2-recomp-core/CMakeLists.txt" OR
   NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/m68k-recomp-core/runtime/m68k_step.h")
    message(FATAL_ERROR "Initialize the SH-2 and 68000 core submodules before configuring saturnllr.")
endif()

add_subdirectory(external/sh2-recomp-core)
add_subdirectory(external/m68k-recomp-core)
add_library(saturnllr_machine STATIC
    engine/machine.c engine/cd_block.c engine/scsp.c engine/scsp_dsp.c engine/scsp_voice.c
    engine/scu.c engine/scu_dsp.c engine/smpc.c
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
option(SATURNLLR_M68K_FALLBACK "Interpret sound CPU catalog misses using Musashi" OFF)
option(SATURNLLR_DESKTOP "Enable the SDL3 window, audio and controller frontend" OFF)
option(SATURNLLR_FRT_WAIT_HLE "Park the slave SH-2 while it waits for a capture pulse" OFF)
set(SATURNLLR_BIOS "" CACHE FILEPATH "Path to an owned 512 KiB Saturn BIOS image")
set(SATURNLLR_BIOS_RAM_IMAGE "" CACHE FILEPATH "Private MPR-17933 work RAM image from 0x06026000")
set(SATURNLLR_BIOS_LATE_IMAGE "" CACHE FILEPATH "Private MPR-17933 work RAM image from 0x060f0000")
set(SATURNLLR_BIOS_RESTART_IMAGE "" CACHE FILEPATH "Private MPR-17933 work RAM image from 0x06010000")
set(SATURNLLR_BIOS_ADDITIONAL_RAM "" CACHE STRING "Additional private work RAM catalogs as 0xADDRESS=path pairs")
set(SATURNLLR_SOUND_IMAGE "" CACHE FILEPATH "Private 68000 sound program uploaded by the BIOS")
set(SATURNLLR_SOUND_ADDITIONAL "" CACHE STRING "Additional private 68000 catalogs as 0xADDRESS=path pairs")
set(SATURNLLR_DSP_PROGRAMS "" CACHE STRING "Private raw SCSP DSP programs to compile into the strict probe")
set(SATURNLLR_SCU_DSP_PROGRAMS "" CACHE STRING "Private raw SCU DSP programs to compile into the strict probe")
set(SATURNLLR_M68K_STEP_RECOMP "" CACHE FILEPATH "Path to the shared explicit-PC 68000 generator")
if(SATURNLLR_SH2_INTERPRETER)
    target_compile_definitions(saturnllr_machine PRIVATE SATURNLLR_SH2_INTERPRETER)
    target_link_libraries(saturnllr_machine PRIVATE sh2-recomp-core::interpreter)
endif()
if(SATURNLLR_FRT_WAIT_HLE)
    if(SATURNLLR_SH2_INTERPRETER OR SATURNLLR_M68K_FALLBACK)
        message(FATAL_ERROR "The Saturn capture-wait provider requires a strict native build.")
    endif()
    target_compile_definitions(saturnllr_machine PRIVATE SATURNLLR_FRT_WAIT_HLE)
endif()

if(SATURNLLR_M68K_FALLBACK)
    set(musashi "${CMAKE_CURRENT_SOURCE_DIR}/external/musashi")
    if(NOT EXISTS "${musashi}/m68kcpu.c")
        message(FATAL_ERROR "Initialize external/musashi for the sound CPU reference.")
    endif()
    set(musashi_ops "${CMAKE_CURRENT_BINARY_DIR}/musashi")
    add_executable(saturn_m68kmake "${musashi}/m68kmake.c")
    add_custom_command(OUTPUT "${musashi_ops}/m68kops.c" "${musashi_ops}/m68kops.h"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${musashi_ops}"
        COMMAND saturn_m68kmake "${musashi_ops}" "${musashi}/m68k_in.c"
        DEPENDS saturn_m68kmake "${musashi}/m68k_in.c"
        VERBATIM)
    add_library(saturn_m68k_reference STATIC
        engine/m68k_reference.c "${musashi}/m68kcpu.c" "${musashi}/softfloat/softfloat.c"
        "${musashi_ops}/m68kops.c" "${musashi_ops}/m68kops.h")
    target_compile_features(saturn_m68k_reference PRIVATE c_std_11)
    target_include_directories(saturn_m68k_reference PRIVATE "${musashi}" "${musashi_ops}")
    target_compile_definitions(saturn_m68k_reference PRIVATE
        M68K_EMULATE_010=0 M68K_EMULATE_EC020=0 M68K_EMULATE_020=0
        M68K_EMULATE_030=0 M68K_EMULATE_040=0 M68K_EMULATE_PMMU=0
        M68K_EMULATE_RESET=1 M68K_EMULATE_TRACE=1
        M68K_SEPARATE_READS=1 M68K_SIMULATE_PD_WRITES=1)
    target_link_libraries(saturn_m68k_reference PRIVATE m68k_step_runtime)
    if(NOT MSVC)
        target_link_libraries(saturn_m68k_reference PRIVATE m)
    elseif(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(saturn_m68k_reference PRIVATE /experimental:c11atomics)
    endif()
    target_compile_definitions(saturnllr_machine PRIVATE SATURNLLR_M68K_FALLBACK)
    target_link_libraries(saturnllr_machine PRIVATE saturn_m68k_reference)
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

function(saturn_sound_catalog name subdir image base)
    if(NOT EXISTS "${SATURNLLR_M68K_STEP_RECOMP}")
        message(FATAL_ERROR "Set SATURNLLR_M68K_STEP_RECOMP to generate the sound program catalog.")
    endif()
    set(sound_dir "${CMAKE_CURRENT_BINARY_DIR}/private/${subdir}")
    set(sound_generated "${sound_dir}/${name}_module.c")
    foreach(part RANGE 0 31)
        if(part LESS 10)
            set(part "0${part}")
        endif()
        list(APPEND sound_generated "${sound_dir}/${name}_part${part}.c")
    endforeach()
    add_custom_command(OUTPUT ${sound_generated}
        BYPRODUCTS "${sound_dir}/${name}.h" "${sound_dir}/${name}_coverage.csv"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${sound_dir}"
        COMMAND "${SATURNLLR_M68K_STEP_RECOMP}" "${image}" "${sound_dir}" "${name}" "${base}" --all
        DEPENDS "${SATURNLLR_M68K_STEP_RECOMP}" "${image}"
        VERBATIM)
    target_sources(saturn-bios PRIVATE ${sound_generated})
    set_property(SOURCE runner/bios.c APPEND PROPERTY INCLUDE_DIRECTORIES "${sound_dir}")
endfunction()

if(SATURNLLR_SH2_INTERPRETER OR SATURNLLR_BIOS)
    add_executable(saturn-bios runner/bios.c runner/battery.c)
    target_link_libraries(saturn-bios PRIVATE saturnllr::machine saturnllr::disc)
    if(SATURNLLR_DESKTOP)
        find_package(SDL3 3.2 CONFIG REQUIRED)
        target_sources(saturn-bios PRIVATE runner/desktop.c)
        target_compile_definitions(saturn-bios PRIVATE SATURNLLR_DESKTOP)
        target_link_libraries(saturn-bios PRIVATE SDL3::SDL3)
        if(WIN32 AND TARGET SDL3::SDL3-shared)
            add_custom_command(TARGET saturn-bios POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<TARGET_FILE:SDL3::SDL3-shared>" "$<TARGET_FILE_DIR:saturn-bios>"
                VERBATIM)
        endif()
    endif()
    if(SATURNLLR_SOUND_IMAGE)
        saturn_sound_catalog(saturn_sound sound "${SATURNLLR_SOUND_IMAGE}" 0)
        set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_SOUND)
    endif()
    if(SATURNLLR_SOUND_ADDITIONAL)
        set(sound_declarations "")
        set(sound_entries "")
        set(sound_index 0)
        foreach(spec IN LISTS SATURNLLR_SOUND_ADDITIONAL)
            if(NOT spec MATCHES "^(0x[0-9a-fA-F]+)=(.+)$")
                message(FATAL_ERROR "Expected a 0xADDRESS=path sound RAM catalog entry.")
            endif()
            set(name "saturn_sound_extra${sound_index}")
            saturn_sound_catalog("${name}" "${name}" "${CMAKE_MATCH_2}" "${CMAKE_MATCH_1}")
            string(APPEND sound_declarations "extern const M68kStepModule ${name}_module;\n")
            string(APPEND sound_entries "&${name}_module, ")
            math(EXPR sound_index "${sound_index} + 1")
        endforeach()
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/private/saturn_bios_extra_sound.h"
            CONTENT "${sound_declarations}\n#define SATURNLLR_EXTRA_SOUND_ENTRIES ${sound_entries}\n")
        set_property(SOURCE runner/bios.c APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}/private")
        set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_EXTRA_SOUND)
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
        if(SATURNLLR_DSP_PROGRAMS)
            add_executable(saturn_scsp_dsp_aot tools/scsp-dsp-aot.c)
            target_compile_features(saturn_scsp_dsp_aot PRIVATE c_std_11)
            set(dsp_catalog "${CMAKE_CURRENT_BINARY_DIR}/private/saturn_sound_dsp.c")
            add_custom_command(OUTPUT "${dsp_catalog}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/private"
                COMMAND saturn_scsp_dsp_aot "${dsp_catalog}.tmp" ${SATURNLLR_DSP_PROGRAMS}
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${dsp_catalog}.tmp" "${dsp_catalog}"
                COMMAND "${CMAKE_COMMAND}" -E remove -f "${dsp_catalog}.tmp"
                DEPENDS saturn_scsp_dsp_aot ${SATURNLLR_DSP_PROGRAMS}
                VERBATIM)
            target_sources(saturn-bios PRIVATE "${dsp_catalog}")
            set_property(SOURCE "${dsp_catalog}" APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/engine")
            set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_DSP)
        endif()
        if(SATURNLLR_SCU_DSP_PROGRAMS)
            add_executable(saturn_scu_dsp_aot tools/scu-dsp-aot.c)
            target_compile_features(saturn_scu_dsp_aot PRIVATE c_std_11)
            set(scu_dsp_catalog "${CMAKE_CURRENT_BINARY_DIR}/private/saturn_system_dsp.c")
            add_custom_command(OUTPUT "${scu_dsp_catalog}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/private"
                COMMAND saturn_scu_dsp_aot "${scu_dsp_catalog}.tmp" ${SATURNLLR_SCU_DSP_PROGRAMS}
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${scu_dsp_catalog}.tmp" "${scu_dsp_catalog}"
                COMMAND "${CMAKE_COMMAND}" -E remove -f "${scu_dsp_catalog}.tmp"
                DEPENDS saturn_scu_dsp_aot ${SATURNLLR_SCU_DSP_PROGRAMS}
                VERBATIM)
            target_sources(saturn-bios PRIVATE "${scu_dsp_catalog}")
            set_property(SOURCE "${scu_dsp_catalog}" APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/engine")
            target_compile_definitions(saturn-bios PRIVATE SATURNLLR_NATIVE_SCU_DSP)
        endif()
        if(SATURNLLR_BIOS_RAM_IMAGE OR SATURNLLR_BIOS_LATE_IMAGE OR SATURNLLR_BIOS_RESTART_IMAGE)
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
        if(SATURNLLR_BIOS_RESTART_IMAGE)
            saturn_bios_catalog(saturn_firmware_restart "${SATURNLLR_BIOS_RESTART_IMAGE}" 0x06010000)
            set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_BIOS_RESTART)
        endif()
        if(SATURNLLR_BIOS_ADDITIONAL_RAM)
            set(ram_declarations "")
            set(ram_entries "")
            set(ram_index 0)
            foreach(spec IN LISTS SATURNLLR_BIOS_ADDITIONAL_RAM)
                if(NOT spec MATCHES "^(0x[0-9a-fA-F]+)=(.+)$")
                    message(FATAL_ERROR "Expected a 0xADDRESS=path work RAM catalog entry.")
                endif()
                set(name "saturn_firmware_ram_extra${ram_index}")
                saturn_bios_catalog("${name}" "${CMAKE_MATCH_2}" "${CMAKE_MATCH_1}")
                string(APPEND ram_declarations "extern const Sh2Catalog sh2_catalog_${name};\n")
                string(APPEND ram_entries "&sh2_catalog_${name}, ")
                math(EXPR ram_index "${ram_index} + 1")
            endforeach()
            file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/private/saturn_bios_extra_ram.h"
                CONTENT "${ram_declarations}\n#define SATURNLLR_EXTRA_RAM_ENTRIES ${ram_entries}\n")
            set_property(SOURCE runner/bios.c APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}/private")
            set_property(SOURCE runner/bios.c APPEND PROPERTY COMPILE_DEFINITIONS SATURNLLR_NATIVE_BIOS_EXTRA_RAM)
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
    if(SATURNLLR_M68K_FALLBACK)
        target_compile_definitions(saturn-board-test PRIVATE SATURNLLR_M68K_FALLBACK)
    endif()
    add_test(NAME saturn_board COMMAND saturn-board-test)
endif()
