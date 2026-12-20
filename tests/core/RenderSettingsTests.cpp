#include <doctest/doctest.h>

#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <span>
#include <string>

#include "directxsplat/settings.h"
#include "renderer/RendererLimits.h"
#include "renderer/raster/GaussianShaders.h"

namespace directxsplat {
namespace {

using Microsoft::WRL::ComPtr;

ComPtr<ID3D12ShaderReflection> CreateReflection(IDxcUtils* utils, std::span<const unsigned char> shader) {
  const DxcBuffer buffer{shader.data(), shader.size(), DXC_CP_ACP};
  ComPtr<ID3D12ShaderReflection> reflection;
  REQUIRE(SUCCEEDED(utils->CreateReflection(&buffer, IID_PPV_ARGS(reflection.GetAddressOf()))));
  return reflection;
}

D3D12_SHADER_DESC ReflectShader(IDxcUtils* utils, std::span<const unsigned char> shader, UINT64 requiredFlags = 0) {
  const auto reflection = CreateReflection(utils, shader);
  if (requiredFlags != 0) {
    CHECK((reflection->GetRequiresFlags() & requiredFlags) == requiredFlags);
  }
  D3D12_SHADER_DESC desc{};
  REQUIRE(SUCCEEDED(reflection->GetDesc(&desc)));
  return desc;
}

}

TEST_CASE("RenderType string conversions are lowercase") {
  CHECK(std::string(RenderTypeLabel(RenderType::Color)) == "color");
  CHECK(std::string(RenderTypeLabel(RenderType::Alpha)) == "alpha");
  CHECK(std::string(RenderTypeLabel(RenderType::Depth)) == "depth");
}

TEST_CASE("RenderSettings defaults match UI defaults") {
  const RenderSettings settings{};

  CHECK(settings.renderType == RenderType::Color);
  CHECK(settings.backgroundColor.x == doctest::Approx(0.0f));
  CHECK(settings.backgroundColor.y == doctest::Approx(0.0f));
  CHECK(settings.backgroundColor.z == doctest::Approx(0.0f));
  CHECK_FALSE(settings.gammaCorrection);
  CHECK(settings.antialiasing);
  CHECK(settings.antialiasingStrength == doctest::Approx(1.0f));
  CHECK(settings.fastCulling);
  CHECK_FALSE(settings.collectProjectionHistograms);
}

TEST_CASE("Embedded Gaussian shaders validate as Shader Model 6.0") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  ComPtr<IDxcValidator> validator;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()))));

  auto validate = [&](std::span<const unsigned char> shader, D3D12_SHADER_VERSION_TYPE stage) {
    ComPtr<IDxcBlobEncoding> blob;
    REQUIRE(SUCCEEDED(utils->CreateBlobFromPinned(shader.data(), static_cast<UINT32>(shader.size()), DXC_CP_ACP,
                                                  blob.GetAddressOf())));
    ComPtr<IDxcOperationResult> result;
    REQUIRE(SUCCEEDED(validator->Validate(blob.Get(), DxcValidatorFlags_Default, result.GetAddressOf())));
    HRESULT status = E_FAIL;
    REQUIRE(SUCCEEDED(result->GetStatus(&status)));
    REQUIRE(SUCCEEDED(status));

    const D3D12_SHADER_DESC desc = ReflectShader(utils.Get(), shader);
    CHECK(D3D12_SHVER_GET_TYPE(desc.Version) == stage);
    CHECK(D3D12_SHVER_GET_MAJOR(desc.Version) == 6u);
    CHECK(D3D12_SHVER_GET_MINOR(desc.Version) == 0u);
  };

  validate(embedded::kCSPrepare, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSPrepareWithHistograms, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSPrepareRaster, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSPrepareRasterWithHistograms, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSFillSortTail, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSBuildSortMeta, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSBuildOneSweepDispatchArgs, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSReset, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSResetWithHistograms, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSFinalizeDrawArgs, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kVSMainBeauty, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kVSProjectedBeauty, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSMainBeauty, D3D12_SHVER_PIXEL_SHADER);
  validate(embedded::kVSMainDepth, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kVSProjectedDepth, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSDepth, D3D12_SHVER_PIXEL_SHADER);
}

TEST_CASE("Projection reserves sort entries per wave and skips histogram work by default") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  auto checkPrepare = [&](const auto& shader, const auto& withHistograms) {
    const auto prepare = ReflectShader(utils.Get(), shader, D3D_SHADER_REQUIRES_WAVE_OPS);
    const auto prepareWithHistograms = ReflectShader(utils.Get(), withHistograms, D3D_SHADER_REQUIRES_WAVE_OPS);
    CHECK(prepare.cInterlockedInstructions == 1u);
    CHECK(prepare.cBarrierInstructions == 0u);
    CHECK(prepareWithHistograms.cBarrierInstructions == 2u);
    CHECK(prepareWithHistograms.cInterlockedInstructions == prepare.cInterlockedInstructions + 3u);
  };
  checkPrepare(embedded::kCSPrepare, embedded::kCSPrepareWithHistograms);
  checkPrepare(embedded::kCSPrepareRaster, embedded::kCSPrepareRasterWithHistograms);
  const auto sortMeta = ReflectShader(utils.Get(), embedded::kCSBuildSortMeta);
  const auto reset = ReflectShader(utils.Get(), embedded::kCSReset);
  const auto resetWithHistograms = ReflectShader(utils.Get(), embedded::kCSResetWithHistograms);
  CHECK(sortMeta.cInterlockedInstructions == 0u);
  CHECK(reset.cTextureStoreInstructions < resetWithHistograms.cTextureStoreInstructions);
}

TEST_CASE("Prepare and raster shaders share projection constants and packed scene bindings") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));

  auto checkProjection = [&](std::span<const unsigned char> shader, UINT chunkSlot) {
    const auto reflection = CreateReflection(utils.Get(), shader);
    auto checkBinding = [&](const char* name, D3D_SHADER_INPUT_TYPE type, UINT slot) {
      CAPTURE(name);
      D3D12_SHADER_INPUT_BIND_DESC binding{};
      REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName(name, &binding)));
      CHECK(binding.Type == type);
      CHECK(binding.BindPoint == slot);
    };
    checkBinding("PrepConstants", D3D_SIT_CBUFFER, 0u);
    checkBinding("gSceneGaussians", D3D_SIT_BYTEADDRESS, 0u);
    checkBinding("gChunkPrep", D3D_SIT_STRUCTURED, chunkSlot);

    auto* constants = reflection->GetConstantBufferByName("PrepConstants");
    D3D12_SHADER_BUFFER_DESC desc{};
    REQUIRE(SUCCEEDED(constants->GetDesc(&desc)));
    CHECK(desc.Size == 272u);
    auto checkOffset = [&](const char* name, UINT offset) {
      CAPTURE(name);
      D3D12_SHADER_VARIABLE_DESC variable{};
      REQUIRE(SUCCEEDED(constants->GetVariableByName(name)->GetDesc(&variable)));
      CHECK(variable.StartOffset == offset);
    };
    checkOffset("gRenderType", 184u);
    checkOffset("gShadingDegree", 192u);
    checkOffset("gPositiveViewSpaceZ", 196u);
    checkOffset("gGammaCorrection", 204u);
    checkOffset("gViewportOrigin", 216u);
    checkOffset("gBackgroundColor", 224u);
    checkOffset("gSceneGaussianStride", 244u);
    checkOffset("gRgbaOffset", 256u);
    checkOffset("gShOffset", 260u);
    checkOffset("gIdOffset", 264u);
    checkOffset("gChunkDispatchStride", 268u);
  };

  checkProjection(embedded::kCSPrepare, 1u);
  checkProjection(embedded::kCSPrepareWithHistograms, 1u);
  checkProjection(embedded::kCSPrepareRaster, 1u);
  checkProjection(embedded::kCSPrepareRasterWithHistograms, 1u);
  checkProjection(embedded::kVSMainBeauty, 2u);
  checkProjection(embedded::kVSMainDepth, 2u);
}

TEST_CASE("Projected vertex shaders read the sorted scene indices and the records written by prepare") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  auto checkRecord = [&](std::span<const unsigned char> shader, bool prepare) {
    const auto reflection = CreateReflection(utils.Get(), shader);
    D3D12_SHADER_INPUT_BIND_DESC binding{};
    const char* name = prepare ? "gOutRasterGaussians" : "gRasterGaussians";
    REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName(name, &binding)));
    CHECK(binding.Type == (prepare ? D3D_SIT_UAV_RWSTRUCTURED : D3D_SIT_STRUCTURED));
    CHECK(binding.BindPoint == (prepare ? 3u : 4u));
    CHECK(binding.NumSamples == renderer_internal::kRasterGaussianStride);
    if (!prepare) {
      REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName("gSortedSceneIndices", &binding)));
      CHECK(binding.BindPoint == 1u);
      CHECK(FAILED(reflection->GetResourceBindingDescByName("gSceneGaussians", &binding)));
      CHECK(FAILED(reflection->GetResourceBindingDescByName("gChunkPrep", &binding)));
      CHECK(FAILED(reflection->GetResourceBindingDescByName("gSceneIndexToChunk", &binding)));
    }
  };
  checkRecord(embedded::kCSPrepareRaster, true);
  checkRecord(embedded::kCSPrepareRasterWithHistograms, true);
  checkRecord(embedded::kVSProjectedBeauty, false);
  checkRecord(embedded::kVSProjectedDepth, false);
}

}  // namespace directxsplat
