#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <source_location>
#include <span>

#include "app/render/ViewerShaders.h"
#include "renderer/RendererLimits.h"
#include "renderer/raster/GaussianShaders.h"
#include "renderer/sort/OneSweepShaders.h"

namespace directxsplat {
namespace {

using Microsoft::WRL::ComPtr;

bool HasShaderSignature(std::span<const unsigned char> shader) {
  // The DXBC container starts with a four-byte tag and a 16-byte hash.
  if (shader.size() < 20) {
    return false;
  }
  const auto hash = shader.subspan(4, 16);
  for (const int marker : {0x00, 0x01, 0x02}) {
    if (std::ranges::all_of(hash, [marker](unsigned char byte) { return byte == marker; })) {
      return false;
    }
  }
  return true;
}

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

}  // namespace

TEST_CASE("Shader signatures reject empty hashes and validation bypass markers") {
  std::array<unsigned char, 20> header{'D', 'X', 'B', 'C'};
  for (const int marker : {0x00, 0x01, 0x02}) {
    std::fill(header.begin() + 4, header.end(), static_cast<unsigned char>(marker));
    CHECK_FALSE(HasShaderSignature(header));
  }
  header.back() = 0x03;
  CHECK(HasShaderSignature(header));
  CHECK_FALSE(HasShaderSignature(std::span(header).first(19)));
}

TEST_CASE("Embedded shaders validate against their target shader models") {
  ComPtr<IDxcUtils> utils;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()))));
  ComPtr<IDxcValidator> validator;
  REQUIRE(SUCCEEDED(DxcCreateInstance(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()))));

  auto validate = [&](std::span<const unsigned char> shader, D3D12_SHADER_VERSION_TYPE stage,
                      uint32_t minor = 0, uint32_t threads = 0, bool native16 = false,
                      std::source_location location = std::source_location::current()) {
    CAPTURE(location.line());
    REQUIRE(HasShaderSignature(shader));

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
  OneSweepDeviceInfo info{};
  auto& adapter = info.adapter;
  auto& wave = info.wave;
  wave.WaveOps = TRUE;
  wave.WaveLaneCountMin = 32;
  wave.WaveLaneCountMax = 32;
  auto check = [&](uint32_t model, bool native16, uint32_t partitionSize, std::span<const unsigned char> shader) {
    CAPTURE(adapter.DeviceId);
    CAPTURE(model);
    CAPTURE(native16);
    info.shaderModel = static_cast<D3D_SHADER_MODEL>(model);
    info.native16 = native16;
    const auto variant = SelectOneSweepVariant(info);
    CHECK(info.CheckVariantSupport(variant).ok);
    CHECK(variant.partitionSize == partitionSize);
    CHECK(std::ranges::equal(OneSweepDigitBinningShader(variant), shader));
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

  wave.WaveLaneCountMin = 16;
  check(0x67, true, 1792, embedded::kDigitBinning1792Native16);
  adapter.DeviceId = 0x1d02;
  check(0x60, false, 1792, embedded::kDigitBinning1792);

  adapter.VendorId = 0x1002;
  adapter.DeviceId = 0x744c;
  check(0x66, true, 2560, embedded::kDigitBinning2560Native16);
  wave.WaveLaneCountMin = 32;
  wave.WaveLaneCountMax = 64;
  check(0x65, true, 1792, embedded::kDigitBinning1792Native16);
  check(0x66, false, 2560, embedded::kDigitBinning2560);
  check(0x66, true, 2560, embedded::kDigitBinning2560Native16);
  wave.WaveLaneCountMin = 64;
  check(0x67, false, 1792, embedded::kDigitBinning1792);
}

TEST_CASE("OneSweep only skips variants that the device cannot run") {
  OneSweepDeviceInfo info{};
  info.shaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
  info.wave.WaveOps = TRUE;
  info.wave.WaveLaneCountMin = 32;
  info.wave.WaveLaneCountMax = 64;
  for (const uint32_t partition : {1792u, 2560u, 3584u, 7680u}) {
    CAPTURE(partition);
    info.native16 = false;
    CHECK(info.CheckVariantSupport({partition, false}).ok);
    CHECK_FALSE(info.CheckVariantSupport({partition, true}).ok);
    info.native16 = true;
    CHECK(info.CheckVariantSupport({partition, true}).ok);
  }
  info.shaderModel = static_cast<D3D_SHADER_MODEL>(0x51);
  CHECK_FALSE(info.CheckVariantSupport({1792, false}).ok);
  info.shaderModel = static_cast<D3D_SHADER_MODEL>(0x61);
  CHECK(info.CheckVariantSupport({1792, false}).ok);
  CHECK_FALSE(info.CheckVariantSupport({1792, true}).ok);
  info.shaderModel = static_cast<D3D_SHADER_MODEL>(0x65);
  CHECK_FALSE(info.CheckVariantSupport({2560, false}).ok);
  CHECK_FALSE(info.CheckVariantSupport({2560, true}).ok);
  info.shaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
  info.wave.WaveLaneCountMin = 64;
  CHECK_FALSE(info.CheckVariantSupport({2560, false}).ok);
  CHECK(info.CheckVariantSupport({7680, true}).ok);
  info.wave.WaveLaneCountMin = info.wave.WaveLaneCountMax = 16;
  CHECK(info.CheckVariantSupport({1792, true}).ok);
  CHECK_FALSE(info.CheckVariantSupport({2560, false}).ok);
  CHECK_FALSE(info.CheckVariantSupport({3584, false}).ok);
  CHECK_FALSE(info.CheckVariantSupport({7680, true}).ok);
  info.wave.WaveOps = FALSE;
  CHECK_FALSE(info.CheckVariantSupport({1792, false}).ok);
  info.wave.WaveOps = TRUE;
  info.adapter.Flags = DXGI_ADAPTER_FLAG_SOFTWARE;
  CHECK_FALSE(info.CheckVariantSupport({1792, false}).ok);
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
