cmake_minimum_required(VERSION 3.22)
project(rawr_multiframe_moltenvk_replay LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

get_filename_component(RAWR_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
find_package(Vulkan REQUIRED)
find_program(GLSLC glslc REQUIRED)

# The multiframe stack builds exactly as in the app, except that sharpness
# links only its host reference.
set(RAW_SHARPNESS_BUILD_VULKAN OFF CACHE BOOL "" FORCE)
set(RAW_SHARPNESS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${RAWR_ROOT}/native/multiframe" "${CMAKE_CURRENT_BINARY_DIR}/multiframe")
# DNG burst input decodes through the app's production DngSource.
add_subdirectory("${RAWR_ROOT}/native/tinydng" "${CMAKE_CURRENT_BINARY_DIR}/tinydng")
add_subdirectory("${RAWR_ROOT}/native/raw_hotpx" "${CMAKE_CURRENT_BINARY_DIR}/raw_hotpx")
# Hybrid Rexture anchor: the binned full-size base uses the app's BayerBinner.
add_subdirectory("${RAWR_ROOT}/native/raw_ingress" "${CMAKE_CURRENT_BINARY_DIR}/raw_ingress")
# Hybrid luma-from-demosaic verification: the app's embedded demosaicer shaders.
set(RAW_DEMOSAIC_EMBED_SHADERS ON CACHE BOOL "" FORCE)
add_subdirectory("${RAWR_ROOT}/native/raw_demosaic" "${CMAKE_CURRENT_BINARY_DIR}/raw_demosaic")
# Host Android logging stub for the hybrid GPU modules (diagnostics/logging/NativeLog.h).
include_directories(SYSTEM "${RAWR_ROOT}/tests/native/capture_stubs")

set(GEN "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN}")
set(EMBED "${RAWR_ROOT}/native/vk_common/cmake/EmbedBinary.cmake")
set(ZSL_SPV "${GEN}/raw_zsl_codec_decode.spv")
set(ZSL_HDR "${GEN}/raw_zsl_codec_decode.h")
add_custom_command(OUTPUT "${ZSL_SPV}" "${ZSL_HDR}"
  COMMAND "${GLSLC}"
    "${RAWR_ROOT}/native/zsl_codec/raw_zsl_codec_decode.comp" -o "${ZSL_SPV}"
  COMMAND "${CMAKE_COMMAND}" -DINPUT=${ZSL_SPV} -DOUTPUT=${ZSL_HDR}
    -DSYMBOL=raw_zsl_codec_decode_spv -P "${EMBED}"
  DEPENDS "${RAWR_ROOT}/native/zsl_codec/raw_zsl_codec_decode.comp" "${EMBED}" VERBATIM)
add_custom_target(rawr_multiframe_replay_shaders DEPENDS "${ZSL_SPV}" "${ZSL_HDR}")

# Hybrid Rexture post-merge stages, embedded exactly like the app's copies.
set(HYBRID_REPLAY_HDRS "")
set(CHROMA_TRANSFER_SHADER_DIR "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/chroma_transfer/shaders")
foreach(CHROMA_TRANSFER_PASS cell_donor cell_full fit apply whiten down core up_add unwhiten level_probe)
  set(CHROMA_${CHROMA_TRANSFER_PASS}_SPV "${GEN}/chroma_transfer_${CHROMA_TRANSFER_PASS}.spv")
  set(CHROMA_${CHROMA_TRANSFER_PASS}_HDR "${GEN}/chroma_transfer_${CHROMA_TRANSFER_PASS}.h")
  add_custom_command(OUTPUT "${CHROMA_${CHROMA_TRANSFER_PASS}_SPV}" "${CHROMA_${CHROMA_TRANSFER_PASS}_HDR}"
    COMMAND "${GLSLC}"
      "${CHROMA_TRANSFER_SHADER_DIR}/chroma_transfer_${CHROMA_TRANSFER_PASS}.comp"
      -o "${CHROMA_${CHROMA_TRANSFER_PASS}_SPV}"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${CHROMA_${CHROMA_TRANSFER_PASS}_SPV}
      -DOUTPUT=${CHROMA_${CHROMA_TRANSFER_PASS}_HDR}
      -DSYMBOL=chroma_transfer_${CHROMA_TRANSFER_PASS}_spv -P "${EMBED}"
    DEPENDS "${CHROMA_TRANSFER_SHADER_DIR}/chroma_transfer_${CHROMA_TRANSFER_PASS}.comp" "${EMBED}" VERBATIM)
  list(APPEND HYBRID_REPLAY_HDRS "${CHROMA_${CHROMA_TRANSFER_PASS}_HDR}")
endforeach()
set(LUMA_DENOISE_SHADER_DIR "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/luma_denoise/shaders")
foreach(LUMA_DENOISE_PASS vst down band energy alpha up_add commit)
  set(LUMA_${LUMA_DENOISE_PASS}_SPV "${GEN}/luma_denoise_${LUMA_DENOISE_PASS}.spv")
  set(LUMA_${LUMA_DENOISE_PASS}_HDR "${GEN}/luma_denoise_${LUMA_DENOISE_PASS}.h")
  add_custom_command(OUTPUT "${LUMA_${LUMA_DENOISE_PASS}_SPV}" "${LUMA_${LUMA_DENOISE_PASS}_HDR}"
    COMMAND "${GLSLC}"
      "${LUMA_DENOISE_SHADER_DIR}/luma_denoise_${LUMA_DENOISE_PASS}.comp"
      -o "${LUMA_${LUMA_DENOISE_PASS}_SPV}"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${LUMA_${LUMA_DENOISE_PASS}_SPV}
      -DOUTPUT=${LUMA_${LUMA_DENOISE_PASS}_HDR}
      -DSYMBOL=luma_denoise_${LUMA_DENOISE_PASS}_spv -P "${EMBED}"
    DEPENDS "${LUMA_DENOISE_SHADER_DIR}/luma_denoise_${LUMA_DENOISE_PASS}.comp" "${EMBED}" VERBATIM)
  list(APPEND HYBRID_REPLAY_HDRS "${LUMA_${LUMA_DENOISE_PASS}_HDR}")
endforeach()
set(LUMA_DEMOSAIC_SWAP_SPV "${GEN}/luma_demosaic_swap.spv")
set(LUMA_DEMOSAIC_SWAP_HDR "${GEN}/luma_demosaic_swap.h")
add_custom_command(OUTPUT "${LUMA_DEMOSAIC_SWAP_SPV}" "${LUMA_DEMOSAIC_SWAP_HDR}"
  COMMAND "${GLSLC}"
    "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/luma_demosaic/shaders/luma_demosaic_swap.comp"
    -o "${LUMA_DEMOSAIC_SWAP_SPV}"
  COMMAND "${CMAKE_COMMAND}" -DINPUT=${LUMA_DEMOSAIC_SWAP_SPV}
    -DOUTPUT=${LUMA_DEMOSAIC_SWAP_HDR}
    -DSYMBOL=luma_demosaic_swap_spv -P "${EMBED}"
  DEPENDS "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/luma_demosaic/shaders/luma_demosaic_swap.comp"
    "${EMBED}" VERBATIM)
list(APPEND HYBRID_REPLAY_HDRS "${LUMA_DEMOSAIC_SWAP_HDR}")

add_executable(rawr_multiframe_moltenvk_replay
  main.cpp
  "${RAWR_ROOT}/native/zsl_container/src/ZslContainer.cpp"
  "${RAWR_ROOT}/native/zsl_codec/src/ZslDecoder.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/color/ColorMath.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/color/ColorCalibration.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/color/DcpProfile.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/renderer/DngSource.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/renderer/SourceCaptureExif.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/chroma_transfer/ChromaTransferGpu.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/luma_denoise/LumaDenoiseGpu.cpp"
  "${RAWR_ROOT}/app/src/main/cpp/capture/multiframe/luma_demosaic/LumaDemosaicGpu.cpp"
  "${ZSL_HDR}"
  ${HYBRID_REPLAY_HDRS})
add_dependencies(rawr_multiframe_moltenvk_replay rawr_multiframe_replay_shaders)
target_include_directories(rawr_multiframe_moltenvk_replay PRIVATE
  "${GEN}"
  "${RAWR_ROOT}/app/src/main/cpp"
  "${RAWR_ROOT}/native/vk_common/testing"
  "${RAWR_ROOT}/tools/common"
  "${RAWR_ROOT}/native/zsl_container/include"
  "${RAWR_ROOT}/native/raw_hotpx/include")
target_link_libraries(rawr_multiframe_moltenvk_replay PRIVATE raw_gpu_pipeline raw_multiframe_output raw_sharpness::reference rawr_tinydng rawr::raw_hotpx rawr::raw_ingress rawr::vk_common raw_demosaic::embedded_shaders Vulkan::Vulkan)
if(CMAKE_CXX_COMPILER_ID MATCHES "AppleClang|Clang|GNU")
  target_compile_options(rawr_multiframe_moltenvk_replay PRIVATE -O3 -Wall -Wextra -Wpedantic)
endif()
