if(NOT DEFINED DIRECTXSPLAT_BUILD_DIR)
  message(FATAL_ERROR "DIRECTXSPLAT_BUILD_DIR is required")
endif()
if(NOT DEFINED DIRECTXSPLAT_CONFIG)
  message(FATAL_ERROR "DIRECTXSPLAT_CONFIG is required")
endif()
if(NOT DEFINED DIRECTXSPLAT_GENERATOR)
  message(FATAL_ERROR "DIRECTXSPLAT_GENERATOR is required")
endif()

set(prefix "${DIRECTXSPLAT_BUILD_DIR}/install-consumer-smoke/${DIRECTXSPLAT_CONFIG}/prefix")
set(consumer_source "${DIRECTXSPLAT_BUILD_DIR}/install-consumer-smoke/${DIRECTXSPLAT_CONFIG}/src")
set(consumer_build "${DIRECTXSPLAT_BUILD_DIR}/install-consumer-smoke/${DIRECTXSPLAT_CONFIG}/build")
set(stage "${DIRECTXSPLAT_BUILD_DIR}/install-consumer-smoke/${DIRECTXSPLAT_CONFIG}/stage")

file(REMOVE_RECURSE "${prefix}" "${consumer_source}" "${consumer_build}" "${stage}")
file(MAKE_DIRECTORY "${consumer_source}")

file(WRITE "${consumer_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(DirectXSplatInstalledConsumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(DirectXSplat CONFIG REQUIRED)
get_target_property(links DirectXSplat::DirectXSplat INTERFACE_LINK_LIBRARIES)
string(TOLOWER "${links}" links)
if(links MATCHES "dxcompiler|dxil|d3dcompiler")
  message(FATAL_ERROR "Installed DirectXSplat target should not link consumers to a shader compiler")
endif()
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE DirectXSplat::DirectXSplat)
install(TARGETS consumer RUNTIME DESTINATION .)
]=])

file(WRITE "${consumer_source}/main.cpp" [=[
#include <directxsplat/context.h>
#include <directxsplat/directxsplat.h>
#include <directxsplat/gpu_resources.h>
#include <directxsplat/io.h>
#include <directxsplat/renderer.h>

int main(int argc, char** argv) {
  if (argc > 1) {
    const auto splats = directxsplat::LoadFromPly(argv[1]);
    if (!splats.ok()) {
      return 1;
    }
    const auto cameras = directxsplat::MakeOrbitCameraSet(splats.value, 1, 64, 64);
    if (cameras.cameras.empty()) {
      return 1;
    }
    directxsplat::DrawOptions options{};
    options.width = 64;
    options.height = 64;
    const auto image = directxsplat::Draw(splats.value, cameras.cameras.front(), options);
    if (!image.ok() || image.value.pixels.size() != 64u * 64u * 4u) {
      return 1;
    }
  }

  directxsplat::D3D12Context context{};
  directxsplat::Renderer renderer{};
  directxsplat::RendererConfig rendererConfig{};
  directxsplat::Scene scene{};
  directxsplat::RenderInput input{};
  directxsplat::RenderTargetBinding target{};
  directxsplat::RenderFrameContext frameContext{};
  directxsplat::RenderSubmissionInfo submission{};
  directxsplat::GpuBufferView buffer{};
  directxsplat::GpuTextureView texture{};
  directxsplat::GpuFrameResources frameResources{};
  directxsplat::UploadedSceneHandle uploadedScene{};
  directxsplat::UploadedChunkHandle uploadedChunk{};
  directxsplat::SceneMutationToken mutation{};
  directxsplat::SceneAccessInfo accessInfo{};
  directxsplat::UploadedSceneInfo sceneInfo{};
  directxsplat::UploadedChunkInfo chunkInfo{};
  directxsplat::UploadedSceneGpuResources sceneResources{};
  directxsplat::UploadedChunkGpuResources chunkResources{};
  directxsplat::UploadSyncPoint uploadSync{};
  directxsplat::DrawOptions draw{};
  directxsplat::ViewerConfig viewer{};
  viewer.width = 640;
  viewer.height = 480;

  return context.Device() == nullptr &&
                 !renderer.IsDeviceLost() &&
                 rendererConfig.maxUploadsPerFrame > 0 &&
                 scene.splatSets.empty() &&
                 input.viewportWidth == 1 &&
                 target.colorTarget == nullptr &&
                 !frameContext.HasFence() &&
                 !submission.submissionRequired &&
                 !buffer.IsValid() &&
                 !texture.IsValid() &&
                 !frameResources.colorValid &&
                 !uploadedScene.IsValid() &&
                 !uploadedChunk.IsValid() &&
                 !mutation.IsValid() &&
                 !accessInfo.readyToRender &&
                 !sceneInfo.readyToRender &&
                 !chunkInfo.resident &&
                 sceneResources.chunks.empty() &&
                 chunkResources.format == directxsplat::UploadedSceneBufferFormat::Unknown &&
                 !uploadSync.IsValid() &&
                 draw.width == 1600 &&
                 viewer.width == 640
             ? 0
             : 1;
}
]=])

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${DIRECTXSPLAT_BUILD_DIR}" --config "${DIRECTXSPLAT_CONFIG}" --prefix "${prefix}"
  RESULT_VARIABLE install_result
)
if(NOT install_result EQUAL 0)
  message(FATAL_ERROR "DirectXSplat install failed")
endif()

file(GLOB_RECURSE notices "${prefix}/THIRD_PARTY_NOTICES.txt")
list(LENGTH notices notice_count)
if(NOT notice_count EQUAL 1)
  message(FATAL_ERROR "Expected one installed THIRD_PARTY_NOTICES.txt")
endif()
get_filename_component(docdir "${notices}" DIRECTORY)
foreach(name IN ITEMS LICENSE THIRD_PARTY_NOTICES.txt)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E compare_files "${CMAKE_CURRENT_LIST_DIR}/../${name}" "${docdir}/${name}"
    RESULT_VARIABLE compare_result
  )
  if(NOT compare_result EQUAL 0)
    message(FATAL_ERROR "Installed ${name} is missing or differs from the source file")
  endif()
endforeach()

file(GLOB_RECURSE compiler_dlls "${prefix}/dxcompiler.dll" "${prefix}/dxil.dll" "${prefix}/d3dcompiler*.dll")
if(compiler_dlls)
  message(FATAL_ERROR "DirectXSplat installed shader compiler DLLs: ${compiler_dlls}")
endif()

set(configure_command
  "${CMAKE_COMMAND}"
  -S "${consumer_source}"
  -B "${consumer_build}"
  -G "${DIRECTXSPLAT_GENERATOR}"
  "-DCMAKE_PREFIX_PATH=${prefix}"
)
if(DIRECTXSPLAT_BUILD_TYPE)
  list(APPEND configure_command "-DCMAKE_BUILD_TYPE=${DIRECTXSPLAT_BUILD_TYPE}")
endif()
if(DEFINED DIRECTXSPLAT_GENERATOR_PLATFORM AND NOT DIRECTXSPLAT_GENERATOR_PLATFORM STREQUAL "")
  list(APPEND configure_command -A "${DIRECTXSPLAT_GENERATOR_PLATFORM}")
endif()

execute_process(
  COMMAND ${configure_command}
  RESULT_VARIABLE configure_result
)
if(NOT configure_result EQUAL 0)
  message(FATAL_ERROR "Installed DirectXSplat consumer configure failed")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${consumer_build}" --config "${DIRECTXSPLAT_CONFIG}" --parallel
  RESULT_VARIABLE build_result
)
if(NOT build_result EQUAL 0)
  message(FATAL_ERROR "Installed DirectXSplat consumer build failed")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${consumer_build}" --config "${DIRECTXSPLAT_CONFIG}" --prefix "${stage}"
  COMMAND_ERROR_IS_FATAL ANY
)
execute_process(
  COMMAND "${CMAKE_COMMAND}"
    "-DDIRECTXSPLAT_LINKER=${DIRECTXSPLAT_LINKER}"
    "-DDIRECTXSPLAT_EXECUTABLE=${stage}/consumer.exe"
    -P "${CMAKE_CURRENT_LIST_DIR}/../cmake/CheckRuntimeImports.cmake"
  COMMAND_ERROR_IS_FATAL ANY
)

# Run with just the consumer and its input, outside the build and install directories.
set(scene "")
if(DIRECTXSPLAT_ENABLE_GPU_TESTS)
  set(scene tiny_ascii.ply)
  configure_file("${CMAKE_CURRENT_LIST_DIR}/core/${scene}" "${stage}/${scene}" COPYONLY)
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "PATH=$ENV{SystemRoot}/System32" "${stage}/consumer.exe" ${scene}
  WORKING_DIRECTORY "${stage}"
  RESULT_VARIABLE test_result
)
if(NOT test_result EQUAL 0)
  message(FATAL_ERROR "Installed DirectXSplat consumer run failed")
endif()
