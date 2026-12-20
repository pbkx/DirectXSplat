function(directxsplat_add_core_tests target_name labels)
  add_executable(${target_name} ${ARGN})
  target_link_libraries(${target_name} PRIVATE DirectXSplat::DirectXSplat doctest::doctest)
  target_include_directories(${target_name}
    PRIVATE
      ${PROJECT_SOURCE_DIR}/directxsplat/src
      ${PROJECT_SOURCE_DIR}/directxsplat/src/core
      ${PROJECT_BINARY_DIR}/directxsplat/generated/$<CONFIG>
  )
  target_compile_features(${target_name} PRIVATE cxx_std_20)

  if(COMMAND directxsplat_apply_project_warnings)
    directxsplat_apply_project_warnings(${target_name})
  endif()

  directxsplat_add_test_executable(${target_name} "${labels}")
endfunction()

directxsplat_add_core_tests(DirectXSplatCoreTests "core"
  DiagnosticReferenceTests.cpp
  LayoutInvariantTests.cpp
  LoaderMatrixTests.cpp
  RendererLimitsTests.cpp
  RendererStatisticsTests.cpp
  RenderSettingsTests.cpp
  SceneIoTests.cpp
  SortTests.cpp
)
target_compile_definitions(DirectXSplatCoreTests PRIVATE DIRECTXSPLAT_TEST_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

# Only the shader validation tests need DXC at runtime.
directxsplat_add_core_tests(DirectXSplatShaderTests "shaders;core" ShaderTests.cpp)
target_link_libraries(DirectXSplatShaderTests PRIVATE dxcompiler)
get_filename_component(dxc_dir "${DIRECTXSPLAT_DXC_EXECUTABLE}" DIRECTORY)
set_tests_properties(DirectXSplatShaderTests PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${dxc_dir}")

if(DIRECTXSPLAT_ENABLE_GPU_TESTS)
  directxsplat_add_core_tests(DirectXSplatRendererTests "renderer;core" RendererTests.cpp)
  target_include_directories(DirectXSplatRendererTests PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>)
  foreach(entry IN ITEMS CSCaptureSortCounts CSTestSortPairCapacity)
    directxsplat_compile_shader(DirectXSplatRendererTests "${CMAKE_CURRENT_SOURCE_DIR}/SortCounts.hlsl"
      ${entry} cs_6_0 DEPENDS
      "${PROJECT_SOURCE_DIR}/directxsplat/src/shaders/gaussian_compute.hlsl"
      "${PROJECT_SOURCE_DIR}/directxsplat/src/shaders/gaussian_projection.hlsli")
  endforeach()
else()
  message(STATUS "D3D12/WARP renderer tests are disabled because DIRECTXSPLAT_ENABLE_GPU_TESTS=OFF")
endif()
