# Replace a section of the pinned backend, keeping the line at the end marker.
function(directxsplat_replace_imgui_section first next replacement)
  string(FIND "${backend}" "${first}" begin)
  string(FIND "${backend}" "${next}" end)
  if(begin LESS 0 OR end LESS_EQUAL begin)
    message(FATAL_ERROR "Could not locate ImGui DX12 section starting with '${first}'")
  endif()
  string(SUBSTRING "${backend}" 0 ${begin} prefix)
  string(SUBSTRING "${backend}" ${end} -1 suffix)
  set(backend "${prefix}${replacement}${suffix}" PARENT_SCOPE)
endfunction()

function(directxsplat_prepare_imgui_dx12 source output_dir)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
  file(READ "${source}" backend)
  string(SHA256 hash "${backend}")
  if(NOT hash STREQUAL "15771936d7c8be888f9abd1a6b2a24ec08809c6fe29facbcf95f8dd27103a4e9")
    message(FATAL_ERROR "Expected the ImGui 1.91.6 DX12 backend. Review the shader integration before updating ImGui.")
  endif()

  # Compile the same HLSL strings that ship with ImGui. Leave the fetched sources untouched.
  file(MAKE_DIRECTORY "${output_dir}")
  foreach(stage IN ITEMS vertex pixel)
    string(REGEX MATCH "static const char\\* ${stage}Shader =[ \n]*\"([^\"]+)\";" declaration "${backend}")
    if(NOT declaration)
      message(FATAL_ERROR "Could not extract the ImGui DX12 ${stage} shader")
    endif()
    string(REPLACE "\\\n" "\n" shader "${CMAKE_MATCH_1}")
    file(CONFIGURE OUTPUT "${output_dir}/${stage}.hlsl" CONTENT "${shader}\n" @ONLY)
  endforeach()

  directxsplat_replace_imgui_section("#include <d3dcompiler.h>" "// DirectX12 data"
    "#include \"render/ViewerShaders.h\"\n\n")
  directxsplat_replace_imgui_section("    // By using D3DCompile" "    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc;" "")
  directxsplat_replace_imgui_section("    ID3DBlob* vertexShaderBlob;" "        // Create the input layout" [=[
    psoDesc.VS = { directxsplat::embedded::kVSImGui, sizeof(directxsplat::embedded::kVSImGui) };
    psoDesc.PS = { directxsplat::embedded::kPSImGui, sizeof(directxsplat::embedded::kPSImGui) };

    {
]=])
  directxsplat_replace_imgui_section("    // Create the pixel shader" "    // Create the blending setup" "")
  directxsplat_replace_imgui_section("    vertexShaderBlob->Release();" "    if (result_pipeline_state != S_OK)" "")
  file(CONFIGURE OUTPUT "${output_dir}/imgui_impl_dx12.cpp" CONTENT "${backend}" @ONLY)
endfunction()
