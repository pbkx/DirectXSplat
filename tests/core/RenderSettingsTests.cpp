#include <doctest/doctest.h>

#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <span>
#include <string>

#include "app/render/ViewerShaders.h"
#include "directxsplat/settings.h"
#include "renderer/RendererLimits.h"
#include "renderer/raster/GaussianShaders.h"
#include "renderer/sort/OneSweepShaders.h"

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

void CheckShaderBinding(ID3D12ShaderReflection* reflection, const char* name, D3D_SHADER_INPUT_TYPE type, UINT slot) {
  CAPTURE(name);
  D3D12_SHADER_INPUT_BIND_DESC binding{};
  REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName(name, &binding)));
  CHECK(binding.Type == type);
  CHECK(binding.BindPoint == slot);
  CHECK(binding.Space == 0u);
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

TEST_CASE("Embedded shaders validate against their target shader models") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  ComPtr<IDxcValidator> validator;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()))));

  auto validate = [&](std::span<const unsigned char> shader, D3D12_SHADER_VERSION_TYPE stage,
                      uint32_t minor = 0, uint32_t threads = 0, bool native16 = false) {
    ComPtr<IDxcBlobEncoding> blob;
    REQUIRE(SUCCEEDED(utils->CreateBlobFromPinned(shader.data(), static_cast<UINT32>(shader.size()), DXC_CP_ACP,
                                                  blob.GetAddressOf())));
    ComPtr<IDxcOperationResult> result;
    REQUIRE(SUCCEEDED(validator->Validate(blob.Get(), DxcValidatorFlags_Default, result.GetAddressOf())));
    HRESULT status = E_FAIL;
    REQUIRE(SUCCEEDED(result->GetStatus(&status)));
    REQUIRE(SUCCEEDED(status));

    const auto reflection = CreateReflection(utils.Get(), shader);
    D3D12_SHADER_DESC desc{};
    REQUIRE(SUCCEEDED(reflection->GetDesc(&desc)));
    CHECK(D3D12_SHVER_GET_TYPE(desc.Version) == stage);
    CHECK(D3D12_SHVER_GET_MAJOR(desc.Version) == 6u);
    CHECK(D3D12_SHVER_GET_MINOR(desc.Version) == minor);
    CHECK(((reflection->GetRequiresFlags() & D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS) != 0) == native16);
    if (threads != 0) {
      CHECK(reflection->GetThreadGroupSize(nullptr, nullptr, nullptr) == threads);
    }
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

  validate(embedded::kVSCameraFrame, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSCameraFrame, D3D12_SHVER_PIXEL_SHADER);
  validate(embedded::kVSImGui, D3D12_SHVER_VERTEX_SHADER);
  validate(embedded::kPSImGui, D3D12_SHVER_PIXEL_SHADER);

  validate(embedded::kInitSweep, D3D12_SHVER_COMPUTE_SHADER, 0, 256);
  validate(embedded::kGlobalHistogram, D3D12_SHVER_COMPUTE_SHADER, 0, 128);
  validate(embedded::kScan, D3D12_SHVER_COMPUTE_SHADER, 0, 256);
  validate(embedded::kDigitBinning1792, D3D12_SHVER_COMPUTE_SHADER, 0, 256);
  validate(embedded::kDigitBinning1792Native16, D3D12_SHVER_COMPUTE_SHADER, 2, 256, true);
  validate(embedded::kDigitBinning2560, D3D12_SHVER_COMPUTE_SHADER, 6, 512);
  validate(embedded::kDigitBinning2560Native16, D3D12_SHVER_COMPUTE_SHADER, 6, 512, true);
  validate(embedded::kDigitBinning3584, D3D12_SHVER_COMPUTE_SHADER, 0, 512);
  validate(embedded::kDigitBinning3584Native16, D3D12_SHVER_COMPUTE_SHADER, 2, 512, true);
  validate(embedded::kDigitBinning7680, D3D12_SHVER_COMPUTE_SHADER, 0, 512);
  validate(embedded::kDigitBinning7680Native16, D3D12_SHVER_COMPUTE_SHADER, 2, 512, true);
}

TEST_CASE("Viewer shaders match the camera and ImGui root signatures") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));

  auto checkTransform = [&](std::span<const unsigned char> shader, const char* name, D3D_SHADER_VARIABLE_CLASS layout) {
    CAPTURE(name);
    const auto reflection = CreateReflection(utils.Get(), shader);
    CheckShaderBinding(reflection.Get(), name, D3D_SIT_CBUFFER, 0u);
    auto* constants = reflection->GetConstantBufferByName(name);
    D3D12_SHADER_BUFFER_DESC desc{};
    REQUIRE(SUCCEEDED(constants->GetDesc(&desc)));
    CHECK(desc.Size == 16 * sizeof(float));
    D3D12_SHADER_TYPE_DESC matrix{};
    REQUIRE(SUCCEEDED(constants->GetVariableByIndex(0)->GetType()->GetDesc(&matrix)));
    CHECK(matrix.Class == layout);
    CHECK(matrix.Rows == 4u);
    CHECK(matrix.Columns == 4u);
  };

  checkTransform(embedded::kVSCameraFrame, "FrameConstants", D3D_SVC_MATRIX_ROWS);
  checkTransform(embedded::kVSImGui, "vertexBuffer", D3D_SVC_MATRIX_COLUMNS);
  CHECK(ReflectShader(utils.Get(), embedded::kPSCameraFrame).BoundResources == 0u);
  const auto pixel = CreateReflection(utils.Get(), embedded::kPSImGui);
  CheckShaderBinding(pixel.Get(), "texture0", D3D_SIT_TEXTURE, 0u);
  CheckShaderBinding(pixel.Get(), "sampler0", D3D_SIT_SAMPLER, 0u);
}

TEST_CASE("OneSweep selects a compatible pair shader and matching partition size") {
  DXGI_ADAPTER_DESC1 adapter{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 wave{};
  wave.WaveOps = TRUE;
  wave.WaveLaneCountMin = 32;
  wave.WaveLaneCountMax = 32;
  auto check = [&](uint32_t model, bool native16, uint32_t partitionSize, std::span<const unsigned char> shader) {
    CAPTURE(adapter.DeviceId);
    CAPTURE(model);
    CAPTURE(native16);
    const auto variant = SelectOneSweepVariant(adapter, static_cast<D3D_SHADER_MODEL>(model), wave, native16);
    CHECK(variant.partitionSize == partitionSize);
    CHECK(std::ranges::equal(variant.digitBinning, shader));
  };

  check(0x60, false, 1792, embedded::kDigitBinning1792);
  check(0x61, true, 1792, embedded::kDigitBinning1792);
  check(0x62, true, 1792, embedded::kDigitBinning1792Native16);

  adapter.VendorId = 0x10de;
  adapter.DeviceId = 0x1d02;
  check(0x60, false, 3584, embedded::kDigitBinning3584);
  check(0x62, true, 3584, embedded::kDigitBinning3584Native16);
  adapter.DeviceId = 0x2783;
  check(0x67, false, 7680, embedded::kDigitBinning7680);
  check(0x67, true, 7680, embedded::kDigitBinning7680Native16);

  adapter.VendorId = 0x1002;
  adapter.DeviceId = 0x744c;
  wave.WaveLaneCountMax = 64;
  check(0x65, true, 1792, embedded::kDigitBinning1792Native16);
  check(0x66, false, 2560, embedded::kDigitBinning2560);
  check(0x66, true, 2560, embedded::kDigitBinning2560Native16);
  wave.WaveLaneCountMin = 64;
  check(0x67, false, 1792, embedded::kDigitBinning1792);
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
    CheckShaderBinding(reflection.Get(), "PrepConstants", D3D_SIT_CBUFFER, 0u);
    CheckShaderBinding(reflection.Get(), "gSceneGaussians", D3D_SIT_BYTEADDRESS, 0u);
    CheckShaderBinding(reflection.Get(), "gChunkPrep", D3D_SIT_STRUCTURED, chunkSlot);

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
