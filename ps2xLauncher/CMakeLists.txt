cmake_minimum_required(VERSION 3.21)

project(ps2xLauncher LANGUAGES CXX RC)

# The window where whoever plays chooses the image of their own disc. Only for Windows, and it needs nothing installed.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(ps2x_launcher WIN32 src/main.cpp src/launcher.rc src/launcher.manifest)
set_target_properties(ps2x_launcher PROPERTIES OUTPUT_NAME Launcher)
target_link_libraries(ps2x_launcher PRIVATE bcrypt comctl32 d2d1 dwmapi dwrite ole32 shell32 shlwapi user32 uuid virtdisk)

enable_testing()
add_executable(ps2x_launcher_tests tests/launcher_tests.cpp)
target_include_directories(ps2x_launcher_tests PRIVATE src)
target_link_libraries(ps2x_launcher_tests PRIVATE bcrypt)
add_test(NAME ps2x_launcher_tests COMMAND ps2x_launcher_tests)

foreach(target ps2x_launcher ps2x_launcher_tests)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8 /permissive-)
    endif()
endforeach()
