cmake_minimum_required(VERSION 3.22)
project(adaptive_tone LANGUAGES CXX)

# Adaptive scene-key tone curve applied in place on the scene-linear image
# before the local exposure fusion (tonemap/AdaptiveTone.h).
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

set(AT_GEN ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${AT_GEN})
set(AT_SHADERS ${CMAKE_CURRENT_LIST_DIR}/shaders)
set(AT_COMMON ${CMAKE_CURRENT_LIST_DIR}/../shader_common/shaders)
set(AT_HEADERS)
embed_spirv(at_apply ${AT_SHADERS}/at_apply.comp at_apply_spv OUTPUT_DIR ${AT_GEN} HEADERS_VAR AT_HEADERS
  FLAGS --target-env=vulkan1.1 -O -I${AT_COMMON} -I${AT_SHADERS} DEPENDS ${AT_COMMON}/adaptive_tone.glsl)

add_library(adaptive_tone STATIC src/AdaptiveTone.cpp ${AT_HEADERS})
add_library(rawr::adaptive_tone ALIAS adaptive_tone)
target_include_directories(adaptive_tone PUBLIC include PRIVATE ${AT_GEN})
target_link_libraries(adaptive_tone PUBLIC rawr::vk_common ${VULKAN_LIB})
target_compile_features(adaptive_tone PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(adaptive_tone PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

option(ADAPTIVE_TONE_BUILD_TESTS "Build the host Vulkan validation test" OFF)
if(ADAPTIVE_TONE_BUILD_TESTS)
  add_executable(adaptive_tone_vulkan_test tests/adaptive_tone_vulkan_test.cpp)
  target_include_directories(adaptive_tone_vulkan_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../vk_common/testing
    ${CMAKE_CURRENT_LIST_DIR}/../tonemap_engine/include)
  target_link_libraries(adaptive_tone_vulkan_test PRIVATE rawr::adaptive_tone)
endif()
