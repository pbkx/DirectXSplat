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

file(REMOVE_RECURSE "${prefix}" "${consumer_source}" "${consumer_build}")
file(MAKE_DIRECTORY "${consumer_source}")

file(WRITE "${consumer_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(DirectXSplatInstalledConsumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(DirectXSplat CONFIG REQUIRED)
get_target_property(links DirectXSplat::DirectXSplat INTERFACE_LINK_LIBRARIES)
if(links MATCHES "dxcompiler|d3dcompiler")
  message(FATAL_ERROR "Installed DirectXSplat target should not link consumers to a shader compiler")
endif()
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE DirectXSplat::DirectXSplat)
enable_testing()
add_test(NAME consumer COMMAND consumer ${DIRECTXSPLAT_TEST_SCENE})
if(DEFINED DIRECTXSPLAT_RUNTIME_BIN)
  set_tests_properties(consumer PROPERTIES
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${DIRECTXSPLAT_RUNTIME_BIN}"
  )
endif()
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

if(EXISTS "${prefix}/bin/dxcompiler.dll" OR EXISTS "${prefix}/bin/dxil.dll")
  message(FATAL_ERROR "DirectXSplat should not install the DXC runtime")
endif()

set(configure_command
  "${CMAKE_COMMAND}"
  -S "${consumer_source}"
  -B "${consumer_build}"
  -G "${DIRECTXSPLAT_GENERATOR}"
  "-DCMAKE_PREFIX_PATH=${prefix}"
  "-DDIRECTXSPLAT_RUNTIME_BIN=${prefix}/bin"
)
if(DIRECTXSPLAT_BUILD_TYPE)
  list(APPEND configure_command "-DCMAKE_BUILD_TYPE=${DIRECTXSPLAT_BUILD_TYPE}")
endif()
if(DEFINED DIRECTXSPLAT_GENERATOR_PLATFORM AND NOT DIRECTXSPLAT_GENERATOR_PLATFORM STREQUAL "")
  list(APPEND configure_command -A "${DIRECTXSPLAT_GENERATOR_PLATFORM}")
endif()
if(DIRECTXSPLAT_ENABLE_GPU_TESTS)
  configure_file("${CMAKE_CURRENT_LIST_DIR}/core/tiny_ascii.ply" "${consumer_build}/tiny_ascii.ply" COPYONLY)
  list(APPEND configure_command "-DDIRECTXSPLAT_TEST_SCENE=tiny_ascii.ply")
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
  COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer_build}" -C "${DIRECTXSPLAT_CONFIG}" --output-on-failure
  RESULT_VARIABLE test_result
)
if(NOT test_result EQUAL 0)
  message(FATAL_ERROR "Installed DirectXSplat consumer run failed")
endif()
