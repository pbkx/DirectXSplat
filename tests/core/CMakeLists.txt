add_executable(DirectXSplatCoreTests
  DiagnosticReferenceTests.cpp
  LayoutInvariantTests.cpp
  LoaderMatrixTests.cpp
  RendererLimitsTests.cpp
  RendererStatisticsTests.cpp
  RenderSettingsTests.cpp
  SceneIoTests.cpp
  SortTests.cpp
)

target_link_libraries(DirectXSplatCoreTests PRIVATE DirectXSplat::DirectXSplat doctest::doctest dxcompiler)
target_include_directories(DirectXSplatCoreTests
  PRIVATE
    ${PROJECT_SOURCE_DIR}/directxsplat/src
    ${PROJECT_SOURCE_DIR}/directxsplat/src/core
    ${PROJECT_BINARY_DIR}/directxsplat/generated/$<CONFIG>
)
target_compile_definitions(DirectXSplatCoreTests PRIVATE DIRECTXSPLAT_TEST_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(DirectXSplatCoreTests PRIVATE cxx_std_20)

if(COMMAND directxsplat_apply_project_warnings)
  directxsplat_apply_project_warnings(DirectXSplatCoreTests)
endif()

directxsplat_add_test_executable(DirectXSplatCoreTests "core")

# Only the shader validation tests need DXC at runtime.
get_filename_component(dxc_dir "${DIRECTXSPLAT_DXC_EXECUTABLE}" DIRECTORY)
set_tests_properties(DirectXSplatCoreTests PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${dxc_dir}")

if(DIRECTXSPLAT_ENABLE_GPU_TESTS)
  add_executable(DirectXSplatRendererTests
    RendererTests.cpp
  )
  foreach(entry IN ITEMS CSCaptureSortCounts CSTestSortPairCapacity)
    directxsplat_compile_shader(DirectXSplatRendererTests "${CMAKE_CURRENT_SOURCE_DIR}/SortCounts.hlsl"
      ${entry} cs_6_0 DEPENDS
      "${PROJECT_SOURCE_DIR}/directxsplat/src/shaders/gaussian_compute.hlsl"
      "${PROJECT_SOURCE_DIR}/directxsplat/src/shaders/gaussian_projection.hlsli")
  endforeach()

  target_link_libraries(DirectXSplatRendererTests PRIVATE DirectXSplat::DirectXSplat doctest::doctest)
  target_include_directories(DirectXSplatRendererTests
    PRIVATE
      ${PROJECT_SOURCE_DIR}/directxsplat/src
      ${PROJECT_SOURCE_DIR}/directxsplat/src/core
      ${PROJECT_BINARY_DIR}/directxsplat/generated/$<CONFIG>
      ${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>
  )
  target_compile_features(DirectXSplatRendererTests PRIVATE cxx_std_20)

  if(COMMAND directxsplat_apply_project_warnings)
    directxsplat_apply_project_warnings(DirectXSplatRendererTests)
  endif()

  directxsplat_add_test_executable(DirectXSplatRendererTests "renderer;core")
else()
  message(STATUS "D3D12/WARP renderer tests are disabled because DIRECTXSPLAT_ENABLE_GPU_TESTS=OFF")
endif()
