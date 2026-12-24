cmake_minimum_required(VERSION 3.21)

project(ps2xTest LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(gs_cache)
endif()

# Static library with test logic (no main), used by ps2xStudio
add_library(ps2_test_function_table OBJECT
    src/test_function_table.cpp
)

target_include_directories(ps2_test_function_table PRIVATE
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    ${CMAKE_SOURCE_DIR}/ps2xIOP/include
)

add_library(ps2_test_lib STATIC
    src/code_generator_tests.cpp
    src/r5900_decoder_tests.cpp
    src/elf_analyzer_tests.cpp
    src/pad_input_tests.cpp
    src/ps2_runtime_io_tests.cpp
    src/ps2_runtime_kernel_tests.cpp
    src/ps2_runtime_interrupt_tests.cpp
    src/ps2_memory_tests.cpp
    src/ps2_gfx_thread_tests.cpp
    src/ps2_frame_rate_tests.cpp
    src/ps2_vu1_tests.cpp
    src/ps2_vu_tests.cpp
    src/ps2_gs_tests.cpp
    src/ps2_gs_gpu_tests.cpp
    src/ps2_iop_tests.cpp
    src/ps2_sif_rpc_tests.cpp
    src/ps2_sif_dma_tests.cpp
    src/ps2_recompiler_tests.cpp
    src/ps2_runtime_expansion_tests.cpp
    src/ps2_float_semantics_tests.cpp
    src/ps2_ee_fast_tests.cpp
    src/ps2_keyboard_mouse_tests.cpp
    src/ps2_host_settings_tests.cpp
    src/ps2_read_ahead_tests.cpp
    src/ps2_ee_check_tests.cpp
    src/ps2_key_bindings_tests.cpp
    src/ps2_host_texts_tests.cpp
    src/ps2_shader_cache_tests.cpp
    src/ps2_audio_stream_tests.cpp
)

target_include_directories(ps2_test_lib PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/ps2xRecomp/include
    ${CMAKE_SOURCE_DIR}/ps2xAnalyzer/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib
    ${CMAKE_SOURCE_DIR}/ps2xIOP/src
)

target_link_libraries(ps2_test_lib PRIVATE
    ps2_recomp_lib
    ps2_analyzer_lib
    ps2_runtime
    ps2_iop
)

if(UNIX AND NOT APPLE)
    target_link_libraries(ps2_test_lib PRIVATE ${CMAKE_DL_LIBS})
endif()

# The GPU renderer's tests, in builds that have it (see ps2xRuntime/cmake/ParallelGs.cmake).
if(PS2X_PARALLEL_GS_DIR)
    set_source_files_properties(src/ps2_gs_gpu_tests.cpp PROPERTIES COMPILE_DEFINITIONS PS2X_HAS_PARALLEL_GS=1)
endif()

# Random VU1 microprograms and their translation, for the tests of the translator (without Python they are left out).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    set(PS2X_VU1_GENERATOR "${CMAKE_SOURCE_DIR}/ps2xRuntime/tools/vu1gen.py")
    set(PS2X_VU1_RANDOM_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/vu1_random_programs.cpp")
    add_custom_command(
        OUTPUT "${PS2X_VU1_RANDOM_SOURCE}"
        COMMAND "${Python3_EXECUTABLE}" -B "${PS2X_VU1_GENERATOR}" --random 1 32 "${PS2X_VU1_RANDOM_SOURCE}"
        DEPENDS "${PS2X_VU1_GENERATOR}"
        COMMENT "Translating random VU1 microprograms"
        VERBATIM
    )
    target_sources(ps2_test_lib PRIVATE "${PS2X_VU1_RANDOM_SOURCE}")
    set_source_files_properties("${PS2X_VU1_RANDOM_SOURCE}" PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib/vu")
    if(NOT MSVC)
        set_property(SOURCE "${PS2X_VU1_RANDOM_SOURCE}" APPEND PROPERTY COMPILE_OPTIONS "-ffp-contract=off")
    endif()
    set_source_files_properties(src/ps2_vu1_tests.cpp PROPERTIES COMPILE_DEFINITIONS PS2X_VU1_RANDOM_PROGRAMS=1)

    # Random guest functions as the recompiler writes them, and their fast twins, for the tests of that translator.
    set(PS2X_EE_TWIN_TOOL "${CMAKE_SOURCE_DIR}/ps2xRuntime/tools/eefast.py")
    set(PS2X_EE_TWIN_DIR "${CMAKE_CURRENT_BINARY_DIR}/ee_twins")
    set(PS2X_EE_TWIN_SOURCES "${PS2X_EE_TWIN_DIR}/ee_twin_originals.cpp" "${PS2X_EE_TWIN_DIR}/ee_fast_0.cpp" "${PS2X_EE_TWIN_DIR}/ee_fast_register.cpp")
    add_executable(ps2x_ee_twin_functions src/ee_twin_functions.cpp)
    target_include_directories(ps2x_ee_twin_functions PRIVATE ${CMAKE_SOURCE_DIR}/ps2xRecomp/include)
    target_link_libraries(ps2x_ee_twin_functions PRIVATE ps2_recomp_lib)
    add_custom_command(
        OUTPUT ${PS2X_EE_TWIN_SOURCES}
        COMMAND ps2x_ee_twin_functions 1 80 "${PS2X_EE_TWIN_DIR}"
        COMMAND "${Python3_EXECUTABLE}" -B "${PS2X_EE_TWIN_TOOL}" --runner "${PS2X_EE_TWIN_DIR}" --gp 0x220000
                --functions "${PS2X_EE_TWIN_DIR}/functions.txt" --unknown --out "${PS2X_EE_TWIN_DIR}" --files 1
        DEPENDS ps2x_ee_twin_functions "${PS2X_EE_TWIN_TOOL}"
        COMMENT "Recompiling random guest functions and writing their fast twins"
        VERBATIM
    )
    target_sources(ps2_test_lib PRIVATE ${PS2X_EE_TWIN_SOURCES})
    set_source_files_properties(${PS2X_EE_TWIN_SOURCES} PROPERTIES
        INCLUDE_DIRECTORIES "${PS2X_EE_TWIN_DIR}"
        COMPILE_DEFINITIONS PS2X_EE_FAST_TEST=1)
    set_source_files_properties(src/ps2_ee_fast_tests.cpp PROPERTIES COMPILE_DEFINITIONS PS2X_EE_RANDOM_TWINS=1)
endif()

add_executable(ps2x_tests
    src/main.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>
)

option(PRINT_GENERATED_CODE "Print generated code in tests" OFF)
if(PRINT_GENERATED_CODE)

    target_compile_definitions(ps2x_tests PRIVATE PRINT_GENERATED_CODE)
    target_compile_definitions(ps2_test_lib PRIVATE PRINT_GENERATED_CODE)
endif()

target_include_directories(ps2x_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/ps2xRecomp/include
    ${CMAKE_SOURCE_DIR}/ps2xAnalyzer/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
)

target_link_libraries(ps2x_tests PRIVATE
    ps2_test_lib
    ps2_recomp_lib
    ps2_analyzer_lib
    ps2_runtime
)

# VU/GS tests intentionally instantiate large interpreter state.
# Windows executables default to a much smaller stack than Linux, and
# sanitizer/debug instrumentation can push these test frames over 1 MiB.
if(MSVC)
    target_link_options(ps2x_tests PRIVATE "/STACK:8388608")
elseif(MINGW)
    target_link_options(ps2x_tests PRIVATE "--stack,8388608")
endif()

if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
    ps2x_stage_ffmpeg_runtime_dlls(ps2x_tests)
endif()

include("${CMAKE_SOURCE_DIR}/ps2xRuntime/cmake/ReleaseMode.cmake")

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    EnableFastReleaseMode(ps2_test_lib)
    EnableFastReleaseMode(ps2x_tests)
endif()
