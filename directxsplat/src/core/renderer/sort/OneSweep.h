#pragma once

#include <d3d12.h>
#include <dxgi.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>

#include <wrl/client.h>

#include "directxsplat/status.h"

namespace directxsplat {

struct OneSweepVariant {
  uint32_t partitionSize = 0;
  bool native16 = false;
};

struct OneSweepDeviceInfo {
  DXGI_ADAPTER_DESC1 adapter{};
  D3D_SHADER_MODEL shaderModel{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 wave{};
  bool native16 = false;

  bool IsSoftware() const;
  bool CanLockWavesTo32() const;
  bool SupportsNative16() const;
  Status CheckVariantSupport(OneSweepVariant variant) const;
};

Status QueryOneSweepDeviceInfo(ID3D12Device* device, OneSweepDeviceInfo& info);
OneSweepVariant SelectOneSweepVariant(const OneSweepDeviceInfo& info);

struct OneSweepDispatch {
  ID3D12GraphicsCommandList* commandList = nullptr;
  ID3D12Resource* keyPrimaryResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS keyPrimaryUav = 0;
  ID3D12Resource* keyTempResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS keyTempUav = 0;
  ID3D12Resource* valuePrimaryResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS valuePrimaryUav = 0;
  ID3D12Resource* valueTempResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS valueTempUav = 0;
  ID3D12Resource* passHistogramResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS passHistogramUav = 0;
  ID3D12Resource* globalHistogramResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS globalHistogramUav = 0;
  ID3D12Resource* indexResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS indexUav = 0;
  uint32_t elementCount = 0;
};

struct OneSweepIndirectDispatch {
  ID3D12GraphicsCommandList* commandList = nullptr;
  ID3D12Resource* keyPrimaryResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS keyPrimaryUav = 0;
  ID3D12Resource* keyTempResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS keyTempUav = 0;
  ID3D12Resource* valuePrimaryResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS valuePrimaryUav = 0;
  ID3D12Resource* valueTempResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS valueTempUav = 0;
  ID3D12Resource* passHistogramResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS passHistogramUav = 0;
  ID3D12Resource* globalHistogramResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS globalHistogramUav = 0;
  ID3D12Resource* indexResource = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS indexUav = 0;
  ID3D12Resource* argumentBufferResource = nullptr;
  uint64_t initArgsOffset = 0;
  uint64_t histogramArgsOffset = 0;
  uint64_t scanArgsOffset = 0;
  uint64_t digitArgsOffset = 0;
  uint32_t digitPassCount = 4;
};

struct OneSweepResult {
  bool sortedInPrimary = true;
  uint32_t passCount = 4;
};

class OneSweep {
 public:
  OneSweep();
  ~OneSweep();
  Status Initialize(ID3D12Device* device, const OneSweepVariant* requested = nullptr);
  void Shutdown();
  bool IsInitialized() const;
  uint32_t MaxPartitionsForElementCount(uint32_t elementCount) const;
  uint32_t PartitionSize() const;
  Status Dispatch(const OneSweepDispatch& dispatch, OneSweepResult& outResult) const;
  Status DispatchIndirect(const OneSweepIndirectDispatch& dispatch, OneSweepResult& outResult) const;

 private:
  struct Kernel;

  Status InitializeKernels(const OneSweepVariant* requested);
  Status CreateKernel(std::span<const unsigned char> shader,
                      std::initializer_list<uint32_t> uavRegisters,
                      std::unique_ptr<Kernel>& outKernel);

  ID3D12Device* device_ = nullptr;
  uint32_t partitionSize_ = 1;
  std::unique_ptr<Kernel> initSweepKernel_;
  std::unique_ptr<Kernel> globalHistogramKernel_;
  std::unique_ptr<Kernel> scanKernel_;
  std::unique_ptr<Kernel> digitBinningKernel_;
};

}  // namespace directxsplat
