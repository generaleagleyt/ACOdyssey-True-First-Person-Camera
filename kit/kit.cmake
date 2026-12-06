# The ACO Mod Kit, for a mod's CMakeLists.txt:
#
#   include(<kit folder>/kit.cmake)
#   add_library(MyMod SHARED src/main.cpp ...)
#   aco_kit_use(MyMod log sigscan startup overlay)     # the kit modules the mod uses
#
# The kit's source files are compiled into the mod: the .asi needs nothing else at run time.
# Libraries (Dear ImGui, MinHook) come from <kit>/external (scripts/fetch-deps.ps1 downloads them).

set(ACO_KIT_DIR ${CMAKE_CURRENT_LIST_DIR})
set(ACO_KIT_SRC ${ACO_KIT_DIR}/src)
set(ACO_KIT_EXT ${ACO_KIT_DIR}/external)

if(NOT EXISTS ${ACO_KIT_EXT}/imgui/imgui.cpp OR NOT EXISTS ${ACO_KIT_EXT}/minhook/src/hook.c)
    message(FATAL_ERROR "ACO Mod Kit: libraries missing in ${ACO_KIT_EXT}. Run ${ACO_KIT_DIR}/scripts/fetch-deps.ps1")
endif()

if(NOT TARGET minhook)
    add_library(minhook STATIC
        ${ACO_KIT_EXT}/minhook/src/buffer.c
        ${ACO_KIT_EXT}/minhook/src/hook.c
        ${ACO_KIT_EXT}/minhook/src/trampoline.c
        ${ACO_KIT_EXT}/minhook/src/hde/hde64.c)
    target_include_directories(minhook PUBLIC ${ACO_KIT_EXT}/minhook/include)
endif()

if(NOT TARGET imgui)
    add_library(imgui STATIC
        ${ACO_KIT_EXT}/imgui/imgui.cpp
        ${ACO_KIT_EXT}/imgui/imgui_draw.cpp
        ${ACO_KIT_EXT}/imgui/imgui_tables.cpp
        ${ACO_KIT_EXT}/imgui/imgui_widgets.cpp
        ${ACO_KIT_EXT}/imgui/backends/imgui_impl_dx11.cpp
        ${ACO_KIT_EXT}/imgui/backends/imgui_impl_win32.cpp)
    target_include_directories(imgui PUBLIC ${ACO_KIT_EXT}/imgui)
    target_compile_definitions(imgui PUBLIC IMGUI_IMPL_WIN32_DISABLE_GAMEPAD IMGUI_DISABLE_DEMO_WINDOWS)
endif()

# Adds kit modules (file names without extension) to a target, with the kit's include folder and libraries.
function(aco_kit_use target)
    foreach(module ${ARGN})
        if(NOT EXISTS ${ACO_KIT_SRC}/${module}.cpp)
            message(FATAL_ERROR "ACO Mod Kit: no module '${module}' in ${ACO_KIT_SRC}")
        endif()
        target_sources(${target} PRIVATE ${ACO_KIT_SRC}/${module}.cpp)
    endforeach()
    target_include_directories(${target} PRIVATE ${ACO_KIT_SRC})
    target_link_libraries(${target} PRIVATE minhook imgui d3d11 dxgi d3dcompiler)
endfunction()
