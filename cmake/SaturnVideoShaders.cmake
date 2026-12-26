macro(saturnllr_find_dxil_compiler)
    find_program(SATURNLLR_GPU_DXC_DXIL NAMES dxc
        HINTS "$ENV{WindowsSdkDir}/bin/$ENV{WindowsSDKVersion}/x64")
endmacro()

# Several targets can use the shaders. They are compiled once.
function(saturnllr_video_shaders target)
    set(directory "${CMAKE_CURRENT_BINARY_DIR}/video-shaders")
    target_include_directories("${target}" PRIVATE "${directory}")
    if(TARGET saturn_video_shaders)
        add_dependencies("${target}" saturn_video_shaders)
        return()
    endif()
    file(MAKE_DIRECTORY "${directory}")
    if(WIN32)
        saturnllr_find_dxil_compiler()
        if(NOT SATURNLLR_GPU_DXC_DXIL)
            message(FATAL_ERROR "GPU video requires DXC with a DXIL signer. Set SATURNLLR_GPU_DXC_DXIL.")
        endif()
    endif()
    # Windows can use D3D12 with only the Windows SDK. A Vulkan SDK adds SPIR-V.
    find_program(SATURNLLR_GPU_DXC_SPIRV NAMES dxc
        HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin"
        NO_DEFAULT_PATH)
    if(NOT WIN32 AND NOT SATURNLLR_GPU_DXC_SPIRV)
        find_program(SATURNLLR_GPU_DXC_SPIRV NAMES dxc)
        if(NOT SATURNLLR_GPU_DXC_SPIRV)
            message(FATAL_ERROR "GPU video requires a SPIR-V capable DXC. Set SATURNLLR_GPU_DXC_SPIRV.")
        endif()
    endif()
    if(APPLE)
        find_program(SATURNLLR_GPU_SHADERCROSS NAMES shadercross)
        if(NOT SATURNLLR_GPU_SHADERCROSS)
            message(FATAL_ERROR "GPU video on Apple platforms requires SDL_shadercross. Set SATURNLLR_GPU_SHADERCROSS.")
        endif()
    endif()
    set(includes "")
    set(headers "")
    foreach(shader IN ITEMS vdp1 vdp2 present resolve reduce motion cut interpolate)
        set(input "${CMAKE_CURRENT_SOURCE_DIR}/runner/shaders/${shader}.hlsl")
        set(abi "")
        if(shader MATCHES "^vdp[12]$")
            set(abi "${CMAKE_CURRENT_SOURCE_DIR}/engine/${shader}_gpu_frame.h")
        endif()
        set(types "")
        if(WIN32)
            set(dxil "${directory}/${shader}.dxil")
            add_custom_command(OUTPUT "${dxil}"
                COMMAND "${SATURNLLR_GPU_DXC_DXIL}" -nologo -T cs_6_2 -E main -WX -O3 -Fo "${dxil}" "${input}"
                DEPENDS "${input}" "${abi}" VERBATIM)
            list(APPEND types dxil)
        endif()
        if(SATURNLLR_GPU_DXC_SPIRV)
            set(spirv "${directory}/${shader}.spirv")
            add_custom_command(OUTPUT "${spirv}"
                COMMAND "${SATURNLLR_GPU_DXC_SPIRV}" -nologo -T cs_6_2 -E main -WX -O3
                    -spirv -fspv-target-env=vulkan1.1 -fvk-use-dx-layout -Fo "${spirv}" "${input}"
                DEPENDS "${input}" "${abi}" VERBATIM)
            list(APPEND types spirv)
        endif()
        if(APPLE)
            set(msl "${directory}/${shader}.msl")
            add_custom_command(OUTPUT "${msl}"
                COMMAND "${SATURNLLR_GPU_SHADERCROSS}" "${spirv}" -s SPIRV -d MSL -t compute
                    -e main -o "${msl}" --msl-version 2.1.0
                DEPENDS "${spirv}" VERBATIM)
            list(APPEND types msl)
        endif()
        foreach(format IN LISTS types)
            set(symbol "${shader}_${format}")
            set(header "${directory}/${symbol}.h")
            add_custom_command(OUTPUT "${header}"
                COMMAND "${CMAKE_COMMAND}" "-DINPUT=${${format}}" "-DOUTPUT=${header}" "-DSYMBOL=${symbol}"
                    "-DFORMAT=${format}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedVideoShader.cmake"
                DEPENDS "${${format}}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedVideoShader.cmake"
                VERBATIM)
            list(APPEND headers "${header}")
            string(APPEND includes "#include \"${symbol}.h\"\n")
        endforeach()
    endforeach()
    file(GENERATE OUTPUT "${directory}/saturn_video_shaders.h" CONTENT "${includes}")
    add_custom_target(saturn_video_shaders DEPENDS ${headers})
    add_dependencies("${target}" saturn_video_shaders)
endfunction()
