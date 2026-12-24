# Optional GPU renderer for the Graphics Synthesizer: paraLLEl-GS (Vulkan compute shaders, LGPL-3.0), built from a
# checkout kept outside this repository (https://github.com/Arntzen-Software/parallel-gs with its Granite submodule and
# Granite's volk submodule). Defines the static library `parallel-gs`, built only if something links it.
# The checkout needs the changes next to this file, in this order: parallel-gs-full-scanout.patch, parallel-gs-letters.patch
# and parallel-gs-upload-reuse.patch.
function(ps2x_add_parallel_gs source_dir)
    get_filename_component(source_dir "${source_dir}" ABSOLUTE)
    if(NOT EXISTS "${source_dir}/gs/gs_interface.hpp" OR NOT EXISTS "${source_dir}/Granite/third_party/volk/volk.c")
        message(FATAL_ERROR "PS2X_PARALLEL_GS_DIR needs paraLLEl-GS with its Granite and volk submodules: ${source_dir}")
    endif()

    # The headers of the installed Vulkan SDK stand in for Granite's vulkan-headers submodule.
    find_package(Vulkan REQUIRED)

    # Upstream's standalone configuration: no window, shader compiler or asset system, shaders already in SPIR-V.
    set(GRANITE_PLATFORM "null" CACHE STRING "" FORCE)
    set(GRANITE_SHIPPING ON CACHE BOOL "" FORCE)
    foreach(feature IN ITEMS RENDERER VULKAN_SPIRV_CROSS VULKAN_SHADER_MANAGER_RUNTIME_COMPILER VULKAN_SYSTEM_HANDLES
            VULKAN_FOSSILIZE VULKAN_DXGI_INTEROP RENDERDOC_CAPTURE FAST_MATH TOOLS INSTALL_TARGETS)
        set(GRANITE_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()

    # Not through upstream's top-level CMakeLists, which would switch these libraries to the static C runtime.
    set(CMAKE_CXX_STANDARD 14)
    if(MSVC)
        set(PARALLEL_GS_CXX_FLAGS /D_CRT_SECURE_NO_WARNINGS /wd4267 /wd4244 /wd4309 /wd4005 /MP /DNOMINMAX /fp:precise)
    endif()
    add_subdirectory("${source_dir}/Granite" "${CMAKE_BINARY_DIR}/parallel-gs/Granite" EXCLUDE_FROM_ALL)
    add_subdirectory("${source_dir}/gs" "${CMAKE_BINARY_DIR}/parallel-gs/gs" EXCLUDE_FROM_ALL)
endfunction()
