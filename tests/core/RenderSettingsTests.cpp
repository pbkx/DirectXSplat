#include <doctest/doctest.h>

#include <d3d12shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "directxsplat/settings.h"

namespace directxsplat {
namespace {

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::ostringstream out;
  out << file.rdbuf();
  return out.str();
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

TEST_CASE("Projection reserves each sort pair once and skips histogram work by default") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string compute =
      ReadTextFile(root / "directxsplat" / "src" / "shaders" / "gaussian_compute.hlsl");
  REQUIRE_FALSE(compute.empty());

  auto reflect = [&](const char* entry) {
    CAPTURE(entry);
    Microsoft::WRL::ComPtr<ID3DBlob> shader;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(compute.data(), compute.size(), nullptr, nullptr, nullptr, entry, "cs_5_1",
                                  D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                  shader.GetAddressOf(), errors.GetAddressOf());
    REQUIRE_MESSAGE(SUCCEEDED(hr), (errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : entry));
    Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
    REQUIRE(SUCCEEDED(D3DReflect(shader->GetBufferPointer(), shader->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf()))));
    D3D12_SHADER_DESC desc{};
    REQUIRE(SUCCEEDED(reflection->GetDesc(&desc)));
    return desc;
  };

  const D3D12_SHADER_DESC prepare = reflect("CSPrepare");
  const D3D12_SHADER_DESC prepareWithHistograms = reflect("CSPrepareWithHistograms");
  CHECK(prepare.cInterlockedInstructions == 1u);
  CHECK(reflect("CSBuildSortMeta").cInterlockedInstructions == 0u);
  CHECK(prepare.cBarrierInstructions == 0u);
  CHECK(prepareWithHistograms.cBarrierInstructions == 2u);
  CHECK(prepareWithHistograms.cInterlockedInstructions == prepare.cInterlockedInstructions + 3u);
  CHECK(reflect("CSReset").cTextureStoreInstructions < reflect("CSResetWithHistograms").cTextureStoreInstructions);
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
