cmake_minimum_required(VERSION 3.22)
project(raw_hotpx LANGUAGES CXX)

# Raw hot-pixel suppression for Bayer CFAs (vkdt hotpx PR #329 algorithm).
# GLSL lives in native/shader_common/shaders/raw_hotpx.glsl; this module owns
# the host reference and the standalone r16ui -> r16ui Vulkan pass.
if(ANDROID)
  find_library(VULKAN_LIB vulkan REQUIRED)
else()
  find_package(Vulkan REQUIRED)
  set(VULKAN_LIB Vulkan::Vulkan)
endif()
if(NOT GLSLC)
  find_program(GLSLC glslc REQUIRED)
endif()
if(NOT COMMAND embed_spirv)
  include(${CMAKE_CURRENT_LIST_DIR}/../vk_common/cmake/EmbedSpirv.cmake)
endif()
if(NOT TARGET rawr::vk_common)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../vk_common ${CMAKE_CURRENT_BINARY_DIR}/vk_common)
endif()

set(RAWR_HOTPX_GEN ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${RAWR_HOTPX_GEN})
set(RAWR_HOTPX_COMMON ${CMAKE_CURRENT_LIST_DIR}/../shader_common/shaders)
embed_spirv(raw_hotpx ${CMAKE_CURRENT_LIST_DIR}/shaders/raw_hotpx.comp raw_hotpx_spv
  OUTPUT_DIR ${RAWR_HOTPX_GEN} HEADERS_VAR RAWR_HOTPX_HEADERS
  FLAGS --target-env=vulkan1.1 -O -I${RAWR_HOTPX_COMMON}
  DEPENDS ${RAWR_HOTPX_COMMON}/raw_hotpx.glsl ${RAWR_HOTPX_COMMON}/cfa_common.glsl)

add_library(raw_hotpx STATIC src/HotPixelCpu.cpp src/HotPixelVulkan.cpp ${RAWR_HOTPX_HEADERS})
add_library(rawr::raw_hotpx ALIAS raw_hotpx)
target_include_directories(raw_hotpx PUBLIC include PRIVATE ${RAWR_HOTPX_GEN})
target_link_libraries(raw_hotpx PUBLIC rawr::vk_common ${VULKAN_LIB})
target_compile_features(raw_hotpx PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(raw_hotpx PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(RAW_HOTPX_BUILD_TESTS "Build the host Vulkan parity test" OFF)
if(RAW_HOTPX_BUILD_TESTS)
  add_executable(raw_hotpx_vulkan_test tests/raw_hotpx_vulkan_test.cpp)
  target_include_directories(raw_hotpx_vulkan_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../vk_common/testing)
  target_link_libraries(raw_hotpx_vulkan_test PRIVATE rawr::raw_hotpx)
endif()
