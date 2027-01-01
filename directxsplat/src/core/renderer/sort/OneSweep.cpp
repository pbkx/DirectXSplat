#include "renderer/sort/OneSweep.h"

#include <Windows.h>
#include <d3dx12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

#include "GPUSorting/GPUSortingD3D12/Tuner.h"
#include "renderer/sort/OneSweepShaders.h"

namespace directxsplat {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kRadixPasses = 4u;
constexpr uint32_t kGlobalHistPartitionSize = 32768u;
constexpr uint32_t kMaxDispatchDimension = 65535u;
constexpr uint32_t kShaderModel60Value = 0x60u;
constexpr std::array<D3D_SHADER_MODEL, 8> kRequestedShaderModels = {
    static_cast<D3D_SHADER_MODEL>(0x67),
    static_cast<D3D_SHADER_MODEL>(0x66),
    static_cast<D3D_SHADER_MODEL>(0x65),
    static_cast<D3D_SHADER_MODEL>(0x64),
    static_cast<D3D_SHADER_MODEL>(0x63),
    static_cast<D3D_SHADER_MODEL>(0x62),
    static_cast<D3D_SHADER_MODEL>(0x61),
    static_cast<D3D_SHADER_MODEL>(kShaderModel60Value),
};

void UavBarrier(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = resource;
  commandList->ResourceBarrier(1, &barrier);
}

uint32_t DivRoundUp(uint32_t value, uint32_t divisor) {
  return divisor == 0 ? 0u : (value + divisor - 1u) / divisor;
}

}  // namespace

bool OneSweepDeviceInfo::IsSoftware() const {
  return (adapter.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
         _wcsicmp(adapter.Description, L"Microsoft Basic Render Driver") == 0;
}

bool OneSweepDeviceInfo::CanLockWavesTo32() const {
  return shaderModel >= 0x66 && wave.WaveLaneCountMin <= 32 && wave.WaveLaneCountMax >= 32;
}

bool OneSweepDeviceInfo::SupportsNative16() const {
  return native16 && shaderModel >= 0x62;
}

Status OneSweepDeviceInfo::CheckVariantSupport(OneSweepVariant variant) const {
  const bool software = IsSoftware();
  if (!software && static_cast<uint32_t>(shaderModel) < kShaderModel60Value) {
    return Status::Error("OneSweep requires shader model 6.0 or newer");
  }
  if (software || !wave.WaveOps || wave.WaveLaneCountMin < 4) {
    return Status::Error("OneSweep requires hardware wave-op support and does not run on WARP");
  }
  if (variant.partitionSize == 2560 && !CanLockWavesTo32()) {
    return Status::Error("OneSweep 2560 requires shader model 6.6 and 32-lane waves");
  }
  // At 16 lanes the unlocked 512-thread kernels need 32 histograms of 256
  // entries. Neither kernel has room for 8192 entries in shared memory.
  if ((variant.partitionSize == 3584 || variant.partitionSize == 7680) &&
      wave.WaveLaneCountMin <= 16 && wave.WaveLaneCountMax >= 16) {
    return Status::Error("OneSweep partition does not support 16-lane waves");
  }
  if (variant.native16 && !SupportsNative16()) {
    return Status::Error("OneSweep native 16-bit offsets require shader model 6.2 and native 16-bit operations");
  }
  return Status::Ok();
}

OneSweepVariant SelectOneSweepVariant(const OneSweepDeviceInfo& info) {
  // The tuner divides the thread count by the minimum wave size.
  if (info.wave.WaveLaneCountMin == 0) {
    return {};
  }
  GPUSorting::DeviceInfo device{};
  device.vendorId = info.adapter.VendorId;
  device.deviceId = info.adapter.DeviceId;
  device.SIMDWidth = info.wave.WaveLaneCountMin;
  device.SIMDMaxWidth = info.wave.WaveLaneCountMax;
  const auto tuning = Tuner::GetTuningParameters(device, GPUSorting::MODE_PAIRS);

  // Keep the dispatch and scratch sizes in sync with the generic kernel
  // when the device cannot run the tuned variant.
  OneSweepVariant variant{tuning.partitionSize, info.SupportsNative16()};
  if (!info.CheckVariantSupport(variant).ok) {
    variant.partitionSize = 1792u;
  }
  return variant;
}

std::span<const unsigned char> OneSweepDigitBinningShader(OneSweepVariant variant) {
  struct DigitBinningShaders {
    uint32_t partitionSize;
    std::span<const unsigned char> standard;
    std::span<const unsigned char> native16;
  };
  static constexpr DigitBinningShaders variants[] = {
      {1792, embedded::kDigitBinning1792, embedded::kDigitBinning1792Native16},
      {2560, embedded::kDigitBinning2560, embedded::kDigitBinning2560Native16},
      {3584, embedded::kDigitBinning3584, embedded::kDigitBinning3584Native16},
      {7680, embedded::kDigitBinning7680, embedded::kDigitBinning7680Native16},
  };
  for (const auto& shaders : variants) {
    if (shaders.partitionSize == variant.partitionSize) {
      return variant.native16 ? shaders.native16 : shaders.standard;
    }
  }
  return {};
}

struct OneSweep::Kernel {
  ComPtr<ID3D12RootSignature> rootSignature;
  ComPtr<ID3D12PipelineState> pipelineState;
  ComPtr<ID3D12CommandSignature> indirectCommandSignature;
};

OneSweep::OneSweep() = default;

OneSweep::~OneSweep() = default;

bool OneSweep::IsInitialized() const {
  return initSweepKernel_ != nullptr && globalHistogramKernel_ != nullptr && scanKernel_ != nullptr &&
         digitBinningKernel_ != nullptr;
}

uint32_t OneSweep::MaxPartitionsForElementCount(uint32_t elementCount) const {
  return DivRoundUp(std::max<uint32_t>(elementCount, 1u), partitionSize_);
}

uint32_t OneSweep::PartitionSize() const {
  return partitionSize_;
}

Status OneSweep::Initialize(ID3D12Device* device, const OneSweepVariant* requested) try {
  Shutdown();
  device_ = device;
  Status s = InitializeKernels(requested);
  if (!s.ok) {
    Shutdown();
    return s;
  }
  return Status::Ok();
} catch (const std::bad_alloc&) {
  Shutdown();
  return Status::Error("OneSweep allocation failed");
} catch (const std::length_error&) {
  Shutdown();
  return Status::Error("OneSweep allocation failed");
} catch (const std::exception&) {
  Shutdown();
  return Status::Error("OneSweep initialization failed");
} catch (...) {
  Shutdown();
  return Status::Error("OneSweep initialization failed");
}

void OneSweep::Shutdown() {
  initSweepKernel_.reset();
  globalHistogramKernel_.reset();
  scanKernel_.reset();
  digitBinningKernel_.reset();
  partitionSize_ = 1;
  device_ = nullptr;
}

Status QueryOneSweepDeviceInfo(ID3D12Device* device, OneSweepDeviceInfo& info) {
  info = {};
  if (device == nullptr) {
    return Status::Error("invalid OneSweep device");
  }
  auto adapterLuid = device->GetAdapterLuid();
  ComPtr<IDXGIFactory4> factory;
  HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(factory.GetAddressOf()));
  if (FAILED(hr)) {
    return Status::Error("failed creating DXGI factory for OneSweep");
  }

  ComPtr<IDXGIAdapter1> adapter;
  hr = factory->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(adapter.GetAddressOf()));
  if (FAILED(hr)) {
    return Status::Error("failed resolving OneSweep adapter");
  }

  if (FAILED(adapter->GetDesc1(&info.adapter))) {
    return Status::Error("failed querying OneSweep adapter");
  }
  if (info.IsSoftware()) {
    return Status::Ok();
  }

  D3D12_FEATURE_DATA_SHADER_MODEL model{};
  // Numeric values compile with SDKs that predate SM 6.7. Older runtimes require
  // retrying lower models when they reject an unknown maximum with E_INVALIDARG.
  for (const D3D_SHADER_MODEL requestedModel : kRequestedShaderModels) {
    model.HighestShaderModel = requestedModel;
    hr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    if (hr != E_INVALIDARG) {
      break;
    }
  }
  if (FAILED(hr)) {
    return Status::Error("failed querying shader model for OneSweep");
  }

  info.shaderModel = model.HighestShaderModel;
  if (static_cast<uint32_t>(info.shaderModel) < kShaderModel60Value) {
    return Status::Ok();
  }
  hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &info.wave, sizeof(info.wave));
  if (FAILED(hr)) {
    return Status::Error("failed querying D3D12 wave features for OneSweep");
  }

  D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4{};
  hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &options4, sizeof(options4));
  if (FAILED(hr)) {
    return Status::Error("failed querying D3D12 16-bit features for OneSweep");
  }

  info.native16 = options4.Native16BitShaderOpsSupported != FALSE;
  return Status::Ok();
}

Status OneSweep::InitializeKernels(const OneSweepVariant* requested) {
  OneSweepDeviceInfo info{};
  Status s = QueryOneSweepDeviceInfo(device_, info);
  if (!s.ok) return s;

  const auto variant = requested != nullptr ? *requested : SelectOneSweepVariant(info);
  s = info.CheckVariantSupport(variant);
  if (!s.ok) return s;
  const auto digitBinning = OneSweepDigitBinningShader(variant);
  if (digitBinning.empty()) {
    return Status::Error("unsupported OneSweep pair tuning");
  }
  partitionSize_ = variant.partitionSize;

  s = CreateKernel(embedded::kInitSweep, {4, 5, 6}, initSweepKernel_);
  if (!s.ok) return s;
  s = CreateKernel(embedded::kGlobalHistogram, {0, 4}, globalHistogramKernel_);
  if (!s.ok) return s;
  s = CreateKernel(embedded::kScan, {4, 5}, scanKernel_);
  if (!s.ok) return s;
  return CreateKernel(digitBinning, {0, 1, 2, 3, 5, 6}, digitBinningKernel_);
}

Status OneSweep::CreateKernel(std::span<const unsigned char> shader,
                              std::initializer_list<uint32_t> uavRegisters,
                              std::unique_ptr<Kernel>& outKernel) {
  std::vector<CD3DX12_ROOT_PARAMETER1> rootParameters(uavRegisters.size() + 1);
  rootParameters[0].InitAsConstants(4, 0);
  size_t index = 1;
  for (uint32_t reg : uavRegisters) {
    rootParameters[index++].InitAsUnorderedAccessView(reg);
  }

  CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC signatureDesc;
  signatureDesc.Init_1_1(static_cast<UINT>(rootParameters.size()), rootParameters.data(), 0, nullptr);

  ComPtr<ID3DBlob> signatureBlob;
  ComPtr<ID3DBlob> signatureErrors;
  HRESULT hr = D3DX12SerializeVersionedRootSignature(&signatureDesc, D3D_ROOT_SIGNATURE_VERSION_1_1,
                                                     signatureBlob.GetAddressOf(), signatureErrors.GetAddressOf());
  if (FAILED(hr)) {
    return Status::Error("failed serializing OneSweep root signature");
  }

  auto kernel = std::make_unique<Kernel>();
  hr = device_->CreateRootSignature(0, signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(),
                                    IID_PPV_ARGS(kernel->rootSignature.GetAddressOf()));
  if (FAILED(hr)) {
    return Status::Error("failed creating OneSweep root signature");
  }

  D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
  pipelineDesc.pRootSignature = kernel->rootSignature.Get();
  pipelineDesc.CS = {shader.data(), shader.size()};
  hr = device_->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(kernel->pipelineState.GetAddressOf()));
  if (FAILED(hr)) {
    return Status::Error("failed creating OneSweep compute pipeline state");
  }

  D3D12_INDIRECT_ARGUMENT_DESC indirectArgs[2]{};
  indirectArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  indirectArgs[0].Constant.RootParameterIndex = 0;
  indirectArgs[0].Constant.Num32BitValuesToSet = 4;
  indirectArgs[0].Constant.DestOffsetIn32BitValues = 0;
  indirectArgs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC indirectDesc{};
  indirectDesc.ByteStride = sizeof(uint32_t) * 7u;
  indirectDesc.NumArgumentDescs = 2;
  indirectDesc.pArgumentDescs = indirectArgs;
  hr = device_->CreateCommandSignature(&indirectDesc, kernel->rootSignature.Get(),
                                       IID_PPV_ARGS(kernel->indirectCommandSignature.GetAddressOf()));
  if (FAILED(hr)) {
    return Status::Error("failed creating OneSweep indirect command signature");
  }

  outKernel = std::move(kernel);
  return Status::Ok();
}

Status OneSweep::Dispatch(const OneSweepDispatch& dispatch, OneSweepResult& outResult) const {
  outResult = {};
  if (!IsInitialized()) {
    return Status::Error("OneSweep backend is not initialized");
  }
  if (dispatch.commandList == nullptr || dispatch.keyPrimaryResource == nullptr || dispatch.keyPrimaryUav == 0 ||
      dispatch.keyTempResource == nullptr || dispatch.keyTempUav == 0 || dispatch.valuePrimaryResource == nullptr ||
      dispatch.valuePrimaryUav == 0 || dispatch.valueTempResource == nullptr || dispatch.valueTempUav == 0 ||
      dispatch.passHistogramResource == nullptr || dispatch.passHistogramUav == 0 ||
      dispatch.globalHistogramResource == nullptr || dispatch.globalHistogramUav == 0 || dispatch.indexResource == nullptr ||
      dispatch.indexUav == 0 || dispatch.elementCount == 0) {
    return Status::Error("invalid OneSweep dispatch");
  }

  const uint32_t partitions = DivRoundUp(dispatch.elementCount, partitionSize_);
  const uint32_t globalHistPartitions = DivRoundUp(dispatch.elementCount, kGlobalHistPartitionSize);

  auto setKernel = [&](const Kernel& kernel) {
    dispatch.commandList->SetComputeRootSignature(kernel.rootSignature.Get());
    dispatch.commandList->SetPipelineState(kernel.pipelineState.Get());
  };

  setKernel(*initSweepKernel_);
  {
    const uint32_t constants[4] = {0u, 0u, partitions, 0u};
    dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
    dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.globalHistogramUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.passHistogramUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(3, dispatch.indexUav);
    dispatch.commandList->Dispatch(256u, 1u, 1u);
  }
  UavBarrier(dispatch.commandList, dispatch.globalHistogramResource);
  UavBarrier(dispatch.commandList, dispatch.passHistogramResource);
  UavBarrier(dispatch.commandList, dispatch.indexResource);

  setKernel(*globalHistogramKernel_);
  {
    const uint32_t fullBlocks = globalHistPartitions / kMaxDispatchDimension;
    if (fullBlocks > 0) {
      const uint32_t constants[4] = {dispatch.elementCount, 0u, globalHistPartitions, 0u};
      dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
      dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.keyPrimaryUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.globalHistogramUav);
      dispatch.commandList->Dispatch(kMaxDispatchDimension, fullBlocks, 1u);
    }
    const uint32_t partialBlocks = globalHistPartitions - fullBlocks * kMaxDispatchDimension;
    if (partialBlocks > 0) {
      const uint32_t constants[4] = {dispatch.elementCount, 0u, globalHistPartitions, (fullBlocks << 1u) | 1u};
      dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
      dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.keyPrimaryUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.globalHistogramUav);
      dispatch.commandList->Dispatch(partialBlocks, 1u, 1u);
    }
  }
  UavBarrier(dispatch.commandList, dispatch.globalHistogramResource);

  setKernel(*scanKernel_);
  {
    const uint32_t constants[4] = {0u, 0u, partitions, 0u};
    dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
    dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.globalHistogramUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.passHistogramUav);
    dispatch.commandList->Dispatch(kRadixPasses, 1u, 1u);
  }
  UavBarrier(dispatch.commandList, dispatch.passHistogramResource);

  ID3D12Resource* srcKeyResource = dispatch.keyPrimaryResource;
  ID3D12Resource* dstKeyResource = dispatch.keyTempResource;
  ID3D12Resource* srcValueResource = dispatch.valuePrimaryResource;
  ID3D12Resource* dstValueResource = dispatch.valueTempResource;
  D3D12_GPU_VIRTUAL_ADDRESS srcKeyUav = dispatch.keyPrimaryUav;
  D3D12_GPU_VIRTUAL_ADDRESS dstKeyUav = dispatch.keyTempUav;
  D3D12_GPU_VIRTUAL_ADDRESS srcValueUav = dispatch.valuePrimaryUav;
  D3D12_GPU_VIRTUAL_ADDRESS dstValueUav = dispatch.valueTempUav;
  bool sortedInPrimary = true;

  setKernel(*digitBinningKernel_);
  for (uint32_t radixShift = 0u; radixShift < 32u; radixShift += 8u) {
    const uint32_t fullBlocks = partitions / kMaxDispatchDimension;
    if (fullBlocks > 0) {
      const uint32_t constants[4] = {dispatch.elementCount, radixShift, partitions, 0u};
      dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
      dispatch.commandList->SetComputeRootUnorderedAccessView(1, srcKeyUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(2, dstKeyUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(3, srcValueUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(4, dstValueUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(5, dispatch.passHistogramUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(6, dispatch.indexUav);
      dispatch.commandList->Dispatch(kMaxDispatchDimension, fullBlocks, 1u);
      UavBarrier(dispatch.commandList, dispatch.passHistogramResource);
    }

    const uint32_t partialBlocks = partitions - fullBlocks * kMaxDispatchDimension;
    if (partialBlocks > 0) {
      const uint32_t constants[4] = {dispatch.elementCount, radixShift, partitions, 0u};
      dispatch.commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
      dispatch.commandList->SetComputeRootUnorderedAccessView(1, srcKeyUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(2, dstKeyUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(3, srcValueUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(4, dstValueUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(5, dispatch.passHistogramUav);
      dispatch.commandList->SetComputeRootUnorderedAccessView(6, dispatch.indexUav);
      dispatch.commandList->Dispatch(partialBlocks, 1u, 1u);
    }

    UavBarrier(dispatch.commandList, srcKeyResource);
    UavBarrier(dispatch.commandList, srcValueResource);
    UavBarrier(dispatch.commandList, dstKeyResource);
    UavBarrier(dispatch.commandList, dstValueResource);

    std::swap(srcKeyResource, dstKeyResource);
    std::swap(srcValueResource, dstValueResource);
    std::swap(srcKeyUav, dstKeyUav);
    std::swap(srcValueUav, dstValueUav);
    sortedInPrimary = !sortedInPrimary;
  }

  outResult.sortedInPrimary = sortedInPrimary;
  outResult.passCount = kRadixPasses;
  return Status::Ok();
}

Status OneSweep::DispatchIndirect(const OneSweepIndirectDispatch& dispatch, OneSweepResult& outResult) const {
  outResult = {};
  if (!IsInitialized()) {
    return Status::Error("OneSweep backend is not initialized");
  }
  if (dispatch.commandList == nullptr || dispatch.keyPrimaryResource == nullptr || dispatch.keyPrimaryUav == 0 ||
      dispatch.keyTempResource == nullptr || dispatch.keyTempUav == 0 || dispatch.valuePrimaryResource == nullptr ||
      dispatch.valuePrimaryUav == 0 || dispatch.valueTempResource == nullptr || dispatch.valueTempUav == 0 ||
      dispatch.passHistogramResource == nullptr || dispatch.passHistogramUav == 0 ||
      dispatch.globalHistogramResource == nullptr || dispatch.globalHistogramUav == 0 || dispatch.indexResource == nullptr ||
      dispatch.indexUav == 0 || dispatch.argumentBufferResource == nullptr) {
    return Status::Error("invalid OneSweep indirect dispatch");
  }

  auto setKernel = [&](const Kernel& kernel) {
    dispatch.commandList->SetComputeRootSignature(kernel.rootSignature.Get());
    dispatch.commandList->SetPipelineState(kernel.pipelineState.Get());
  };

  setKernel(*initSweepKernel_);
  dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.globalHistogramUav);
  dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.passHistogramUav);
  dispatch.commandList->SetComputeRootUnorderedAccessView(3, dispatch.indexUav);
  dispatch.commandList->ExecuteIndirect(initSweepKernel_->indirectCommandSignature.Get(), 1, dispatch.argumentBufferResource,
                                        dispatch.initArgsOffset, nullptr, 0);
  UavBarrier(dispatch.commandList, dispatch.globalHistogramResource);
  UavBarrier(dispatch.commandList, dispatch.passHistogramResource);
  UavBarrier(dispatch.commandList, dispatch.indexResource);

  setKernel(*globalHistogramKernel_);
  dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.keyPrimaryUav);
  dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.globalHistogramUav);
  dispatch.commandList->ExecuteIndirect(globalHistogramKernel_->indirectCommandSignature.Get(), 1, dispatch.argumentBufferResource,
                                        dispatch.histogramArgsOffset, nullptr, 0);
  UavBarrier(dispatch.commandList, dispatch.globalHistogramResource);

  setKernel(*scanKernel_);
  dispatch.commandList->SetComputeRootUnorderedAccessView(1, dispatch.globalHistogramUav);
  dispatch.commandList->SetComputeRootUnorderedAccessView(2, dispatch.passHistogramUav);
  dispatch.commandList->ExecuteIndirect(scanKernel_->indirectCommandSignature.Get(), 1, dispatch.argumentBufferResource,
                                        dispatch.scanArgsOffset, nullptr, 0);
  UavBarrier(dispatch.commandList, dispatch.passHistogramResource);

  ID3D12Resource* srcKeyResource = dispatch.keyPrimaryResource;
  ID3D12Resource* dstKeyResource = dispatch.keyTempResource;
  ID3D12Resource* srcValueResource = dispatch.valuePrimaryResource;
  ID3D12Resource* dstValueResource = dispatch.valueTempResource;
  D3D12_GPU_VIRTUAL_ADDRESS srcKeyUav = dispatch.keyPrimaryUav;
  D3D12_GPU_VIRTUAL_ADDRESS dstKeyUav = dispatch.keyTempUav;
  D3D12_GPU_VIRTUAL_ADDRESS srcValueUav = dispatch.valuePrimaryUav;
  D3D12_GPU_VIRTUAL_ADDRESS dstValueUav = dispatch.valueTempUav;
  bool sortedInPrimary = true;

  setKernel(*digitBinningKernel_);
  const uint32_t digitPassCount = std::max<uint32_t>(dispatch.digitPassCount, 1u);
  for (uint32_t passIndex = 0; passIndex < digitPassCount; ++passIndex) {
    dispatch.commandList->SetComputeRootUnorderedAccessView(1, srcKeyUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(2, dstKeyUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(3, srcValueUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(4, dstValueUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(5, dispatch.passHistogramUav);
    dispatch.commandList->SetComputeRootUnorderedAccessView(6, dispatch.indexUav);
    dispatch.commandList->ExecuteIndirect(digitBinningKernel_->indirectCommandSignature.Get(), 1, dispatch.argumentBufferResource,
                                          dispatch.digitArgsOffset + static_cast<uint64_t>(passIndex) * sizeof(uint32_t) * 7u,
                                          nullptr, 0);
    UavBarrier(dispatch.commandList, dispatch.passHistogramResource);
    UavBarrier(dispatch.commandList, srcKeyResource);
    UavBarrier(dispatch.commandList, srcValueResource);
    UavBarrier(dispatch.commandList, dstKeyResource);
    UavBarrier(dispatch.commandList, dstValueResource);
    std::swap(srcKeyResource, dstKeyResource);
    std::swap(srcValueResource, dstValueResource);
    std::swap(srcKeyUav, dstKeyUav);
    std::swap(srcValueUav, dstValueUav);
    sortedInPrimary = !sortedInPrimary;
  }

  outResult.sortedInPrimary = sortedInPrimary;
  outResult.passCount = digitPassCount;
  return Status::Ok();
}

}  // namespace directxsplat
