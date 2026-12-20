#include <doctest/doctest.h>

#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <string>

#include "directxsplat/settings.h"
#include "renderer/raster/GaussianShaders.h"

namespace directxsplat {
namespace {

using Microsoft::WRL::ComPtr;

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::ostringstream out;
  out << file.rdbuf();
  return out.str();
}

D3D12_SHADER_DESC ReflectShader(IDxcUtils* utils, std::span<const unsigned char> shader, UINT64 requiredFlags = 0) {
  const DxcBuffer buffer{shader.data(), shader.size(), DXC_CP_ACP};
  ComPtr<ID3D12ShaderReflection> reflection;
  REQUIRE(SUCCEEDED(utils->CreateReflection(&buffer, IID_PPV_ARGS(reflection.GetAddressOf()))));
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
  validate(embedded::kCSFillSortTail, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSBuildSortMeta, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSBuildOneSweepDispatchArgs, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSReset, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSResetWithHistograms, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kCSFinalizeDrawArgs, D3D12_SHVER_COMPUTE_SHADER);
  validate(embedded::kVSMainBeauty, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSMainBeauty, D3D12_SHVER_PIXEL_SHADER);
  validate(embedded::kVSMainDepth, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSDepth, D3D12_SHVER_PIXEL_SHADER);
}

TEST_CASE("Projection reserves sort entries per wave and skips histogram work by default") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  const auto prepare = ReflectShader(utils.Get(), embedded::kCSPrepare, D3D_SHADER_REQUIRES_WAVE_OPS);
  const auto prepareWithHistograms = ReflectShader(utils.Get(), embedded::kCSPrepareWithHistograms, D3D_SHADER_REQUIRES_WAVE_OPS);
  const auto sortMeta = ReflectShader(utils.Get(), embedded::kCSBuildSortMeta);
  const auto reset = ReflectShader(utils.Get(), embedded::kCSReset);
  const auto resetWithHistograms = ReflectShader(utils.Get(), embedded::kCSResetWithHistograms);
  CHECK(prepare.cInterlockedInstructions == 1u);
  CHECK(sortMeta.cInterlockedInstructions == 0u);
  CHECK(prepare.cBarrierInstructions == 0u);
  CHECK(prepareWithHistograms.cBarrierInstructions == 2u);
  CHECK(prepareWithHistograms.cInterlockedInstructions == prepare.cInterlockedInstructions + 3u);
  CHECK(reset.cTextureStoreInstructions < resetWithHistograms.cTextureStoreInstructions);
}

TEST_CASE("Shaders expose render settings constants") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string compute =
      ReadTextFile(root / "directxsplat" / "src" / "shaders" / "gaussian_compute.hlsl");
  const std::string raster =
      ReadTextFile(root / "directxsplat" / "src" / "shaders" / "gaussian_raster.hlsl");

  REQUIRE_FALSE(compute.empty());
  REQUIRE_FALSE(raster.empty());
  CHECK(compute.find("gRenderType") != std::string::npos);
  CHECK(compute.find("gGammaCorrection") != std::string::npos);
  CHECK(compute.find("gBackgroundColor") != std::string::npos);
  CHECK(compute.find("gShadingDegree") != std::string::npos);
  CHECK(raster.find("gRenderType") != std::string::npos);
  CHECK(raster.find("gGammaCorrection") != std::string::npos);
  CHECK(raster.find("gBackgroundColor") != std::string::npos);
  CHECK(raster.find("gShadingDegree") != std::string::npos);
}

}  // namespace directxsplat
