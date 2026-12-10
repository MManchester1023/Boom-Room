cmake_minimum_required(VERSION 3.25)
project(BoomRoom LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Static runtime so the exe runs without MinGW DLLs on PATH.
if(MINGW)
  add_link_options(-static -static-libgcc -static-libstdc++)
endif()

# Find the SDK even when VULKAN_SDK is not in this shell's environment yet.
if(NOT DEFINED ENV{VULKAN_SDK} AND WIN32)
  file(GLOB _vk_sdks LIST_DIRECTORIES true "C:/VulkanSDK/*")
  if(_vk_sdks)
    list(SORT _vk_sdks COMPARE NATURAL ORDER DESCENDING)
    list(GET _vk_sdks 0 _vk_sdk)
    set(ENV{VULKAN_SDK} "${_vk_sdk}")
    message(STATUS "Using Vulkan SDK at ${_vk_sdk}")
  endif()
endif()
find_package(Vulkan REQUIRED COMPONENTS glslc)

include(FetchContent)
set(FETCHCONTENT_QUIET ON)

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.22 GIT_SHALLOW TRUE)
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.93.1 GIT_SHALLOW TRUE)
FetchContent_Declare(vma GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git GIT_TAG v3.5.0 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(SDL3 imgui vma)

add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_link_libraries(imgui PUBLIC SDL3::SDL3 Vulkan::Vulkan)


# ---------------------------------------------------------------- engine (src/engine)
# Knows nothing about Boom Room's materials or levels: the game registers those at start-up.
set(ENGINE_DIR ${CMAKE_SOURCE_DIR}/src/engine)

# Simulation: no window or renderer dependencies, so it can be tested headless. The
# load-path solve uses Vulkan compute when a GPU is available (sim/gpu_fem.cpp).
add_library(boomsim STATIC
  ${ENGINE_DIR}/sim/material.cpp ${ENGINE_DIR}/sim/world.cpp ${ENGINE_DIR}/sim/fem.cpp ${ENGINE_DIR}/sim/gpu_fem.cpp
  ${ENGINE_DIR}/sim/loadpath.cpp ${ENGINE_DIR}/sim/simulation.cpp
  ${ENGINE_DIR}/core/thread_pool.cpp)
target_include_directories(boomsim PUBLIC ${ENGINE_DIR})
target_compile_options(boomsim PRIVATE -O3 -march=x86-64-v3 -Wall -Wextra)
# Vulkan structs are zero-filled with {sType} initialisers.
set_source_files_properties(${ENGINE_DIR}/sim/gpu_fem.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)

# Shaders compiled to C arrays and included at build time.
set(SHADER_SRC ${ENGINE_DIR}/shaders)
set(SHADER_OUT ${CMAKE_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_OUT})
set(SHADER_INCS)
foreach(sh raymarch.comp)
  add_custom_command(OUTPUT ${SHADER_OUT}/${sh}.inc
    COMMAND Vulkan::glslc --target-env=vulkan1.3 -O -mfmt=c ${SHADER_SRC}/${sh} -o ${SHADER_OUT}/${sh}.inc
    DEPENDS ${SHADER_SRC}/${sh} ${SHADER_SRC}/common.glsl)
  list(APPEND SHADER_INCS ${SHADER_OUT}/${sh}.inc)
endforeach()
# Load-path solver kernels: fem.comp built once per kernel (KERNEL=1..10).
foreach(k RANGE 1 10)
  add_custom_command(OUTPUT ${SHADER_OUT}/fem${k}.comp.inc
    COMMAND Vulkan::glslc --target-env=vulkan1.2 -O -DKERNEL=${k} -mfmt=c ${SHADER_SRC}/fem.comp -o ${SHADER_OUT}/fem${k}.comp.inc
    DEPENDS ${SHADER_SRC}/fem.comp)
  list(APPEND SHADER_INCS ${SHADER_OUT}/fem${k}.comp.inc)
endforeach()
add_custom_target(shaders DEPENDS ${SHADER_INCS})
add_dependencies(boomsim shaders)
target_include_directories(boomsim PRIVATE ${SHADER_OUT})
target_link_libraries(boomsim PUBLIC Vulkan::Vulkan)
if(WIN32)
  target_link_libraries(boomsim PUBLIC winmm)  # timeBeginPeriod for the 60 Hz debris thread
endif()

# Renderer: Vulkan voxel ray marcher, window surface (SDL3) and the ImGui backend.
add_library(boomrender STATIC
  ${ENGINE_DIR}/render/vk_context.cpp ${ENGINE_DIR}/render/renderer.cpp ${ENGINE_DIR}/render/vma_impl.cpp)
add_dependencies(boomrender shaders)
target_include_directories(boomrender PUBLIC ${ENGINE_DIR} ${vma_SOURCE_DIR}/include PRIVATE ${SHADER_OUT})
target_link_libraries(boomrender PUBLIC boomsim imgui SDL3::SDL3 Vulkan::Vulkan)
target_compile_options(boomrender PRIVATE -O2 -Wall)

# ---------------------------------------------------------------- game (src/game)
# Boom Room's content (materials, levels), shared by the game and the tests.
add_library(boomgame STATIC src/game/materials.cpp src/game/scenes.cpp)
target_include_directories(boomgame PUBLIC src)
target_link_libraries(boomgame PUBLIC boomsim)
target_compile_options(boomgame PRIVATE -O2 -Wall)

add_executable(boomroom src/game/main.cpp src/game/camera.cpp)
target_link_libraries(boomroom PRIVATE boomgame boomrender boomsim imgui SDL3::SDL3 Vulkan::Vulkan)
target_compile_options(boomroom PRIVATE -O2 -Wall)

enable_testing()
add_executable(sim_tests tests/sim_tests.cpp)
target_link_libraries(sim_tests PRIVATE boomgame boomsim)
add_test(NAME sim_tests COMMAND sim_tests)
