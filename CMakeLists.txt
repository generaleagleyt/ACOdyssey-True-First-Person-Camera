cmake_minimum_required(VERSION 3.20)
project(TrueFirstPersonCamera LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static C runtime: the .asi has no extra DLL dependencies.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The ACO Mod Kit (shared code and libraries): the master copy next to this project on the developer's PC, else the
# copy in kit/ (GitHub; scripts/sync-kit.ps1 refreshes it).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../ACO Mod Kit/kit.cmake")
    set(ACO_KIT "${CMAKE_CURRENT_SOURCE_DIR}/../ACO Mod Kit")
else()
    set(ACO_KIT "${CMAKE_CURRENT_SOURCE_DIR}/kit")
endif()
include("${ACO_KIT}/kit.cmake")

add_library(TrueFirstPersonCamera SHARED
    src/main.cpp
    src/character.cpp
    src/camhook.cpp
    src/bones.cpp
    src/nearfade.cpp
    src/headhide.cpp
    src/gamestates.cpp
    src/dialoguelight.cpp
    src/camtarget.cpp)
aco_kit_use(TrueFirstPersonCamera log sigscan startup overlay gamesettings input callwatch herolink)
target_compile_definitions(TrueFirstPersonCamera PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(TrueFirstPersonCamera PRIVATE /W4 /utf-8)
set_target_properties(TrueFirstPersonCamera PROPERTIES SUFFIX ".asi")

# Stand-in test (no game needed): test/testhost.cpp loads the .asi with a fake character, skeleton and camera.
add_executable(HeadCamTest test/testhost.cpp)
target_compile_definitions(HeadCamTest PRIVATE UNICODE _UNICODE)
target_link_libraries(HeadCamTest PRIVATE d3d11 dxgi)  # the "fade" scene's device
