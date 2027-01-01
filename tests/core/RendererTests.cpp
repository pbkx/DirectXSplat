#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <stdexcept>
#include <sstream>
#include <utility>
#include <vector>

#include "CSCaptureSortCounts.h"
#include "CSTestSortPairCapacity.h"
#include "directxsplat/context.h"
#include "directxsplat/extensions.h"
#include "directxsplat/gpu_resources.h"
#include "directxsplat/math.h"
#include "directxsplat/render_hooks.h"
#include "directxsplat/renderer.h"
#include "directxsplat/scene.h"
#include "directxsplat/settings.h"
#include "directxsplat/sort.h"
#include "directxsplat/types.h"
#include "directxsplat/vram_format.h"
#include "renderer/RendererLimits.h"
#include "renderer/raster/GaussianRasterPipeline.h"
#include "renderer/raster/GaussianShaders.h"
#include "renderer/sort/OneSweep.h"

namespace directxsplat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr float kShC0 = 0.28209479177387814f;
constexpr float kShC1 = 0.4886025119029199f;

struct OffscreenTarget {
  ComPtr<ID3D12Resource> texture;
  ComPtr<ID3D12Resource> readback;
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_CPU_DESCRIPTOR_HANDLE view{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
};

struct OffscreenFrame {
  OffscreenTarget color;
  OffscreenTarget depth;
  RenderTargetBinding binding{};
};

struct FramePixels {
  std::vector<uint8_t> color;
  std::vector<float> depth;
  bool operator==(const FramePixels&) const = default;
};

class RenderHarness {
 public:
  ~RenderHarness() {
    renderer_.Shutdown();
    context_.Shutdown();
    if (fenceEvent_ != nullptr) {
      CloseHandle(fenceEvent_);
      fenceEvent_ = nullptr;
    }
  }

  Status Initialize(const RendererConfig& config = {}) {
    Status status = InitializeDevice();
    if (!status.ok) {
      return status;
    }
    status = context_.Initialize(device_.Get(), queue_.Get(), fence_.Get());
    if (!status.ok) {
      return status;
    }
    return renderer_.Initialize(context_, config);
  }

  Status InitializeDevice() {
    if (ComPtr<ID3D12Debug> debug; SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) {
      debug->EnableDebugLayer();
    }
    if (ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
        SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(dredSettings.GetAddressOf())))) {
      dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }

    HRESULT hr = CreateDXGIFactory2(DXGI_CREATE_FACTORY_DEBUG, IID_PPV_ARGS(factory_.GetAddressOf()));
    if (FAILED(hr)) {
      hr = CreateDXGIFactory2(0, IID_PPV_ARGS(factory_.GetAddressOf()));
    }
    if (FAILED(hr)) {
      return Status::Error("failed creating DXGI factory");
    }

    const bool forceWarp = GetEnvironmentVariableW(L"DXSPLAT_TEST_FORCE_WARP", nullptr, 0) != 0;
    if (!forceWarp) {
      for (UINT adapterIndex = 0; ; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> candidate;
        hr = factory_->EnumAdapterByGpuPreference(adapterIndex,
                                                  DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                  IID_PPV_ARGS(candidate.GetAddressOf()));
        if (hr == DXGI_ERROR_NOT_FOUND) {
          break;
        }
        if (FAILED(hr)) {
          break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
          continue;
        }
        if (SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device_.ReleaseAndGetAddressOf())))) {
          adapter_ = candidate;
          break;
        }
      }
    }

    if (device_ == nullptr) {
      hr = factory_->EnumWarpAdapter(IID_PPV_ARGS(adapter_.ReleaseAndGetAddressOf()));
      if (FAILED(hr)) {
        return Status::Error("failed acquiring WARP adapter");
      }
      hr = D3D12CreateDevice(adapter_.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device_.ReleaseAndGetAddressOf()));
      if (FAILED(hr)) {
        return Status::Error("failed creating D3D12 device");
      }
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue_.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating direct queue");
    }

    hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator_.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating command allocator");
    }

    hr = device_->CreateCommandList(0,
                                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    allocator_.Get(),
                                    nullptr,
                                    IID_PPV_ARGS(commandList_.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating command list");
    }
    commandList_->SetName(L"DirectXSplatCoreTestsCommandList");
    commandList_->Close();

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating fence");
    }

    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fenceEvent_ == nullptr) {
      return Status::Error("failed creating fence event");
    }

    return Status::Ok();
  }

  Status ResetCommandList() {
    HRESULT hr = allocator_->Reset();
    if (FAILED(hr)) {
      return Status::Error("failed resetting command allocator");
    }
    hr = commandList_->Reset(allocator_.Get(), nullptr);
    if (FAILED(hr)) {
      return Status::Error("failed resetting command list");
    }
    return Status::Ok();
  }

  Status QueueUploadSync(UploadSyncPoint sync) {
    if (!sync.IsValid()) {
      return Status::Ok();
    }
    HRESULT hr = queue_->Wait(sync.fence, sync.value);
    if (FAILED(hr)) {
      return Status::Error("failed waiting for upload sync point");
    }
    return Status::Ok();
  }

  Status ExecuteAndWait(UploadSyncPoint sync = {}) {
    Status syncStatus = QueueUploadSync(sync);
    if (!syncStatus.ok) {
      return syncStatus;
    }
    HRESULT hr = commandList_->Close();
    if (FAILED(hr)) {
      return Status::Error("failed closing command list");
    }
    ID3D12CommandList* lists[] = {commandList_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const uint64_t targetFence = ++fenceValue_;
    hr = queue_->Signal(fence_.Get(), targetFence);
    if (FAILED(hr)) {
      return Status::Error("failed signaling fence");
    }
    if (fence_->GetCompletedValue() < targetFence) {
      hr = fence_->SetEventOnCompletion(targetFence, fenceEvent_);
      if (FAILED(hr)) {
        return Status::Error("failed waiting for fence");
      }
      WaitForSingleObject(fenceEvent_, INFINITE);
    }
    return Status::Ok();
  }

  Status CreateCommandList(ComPtr<ID3D12CommandAllocator>& allocator, ComPtr<ID3D12GraphicsCommandList>& commandList) {
    HRESULT hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating command allocator");
    }
    hr = device_->CreateCommandList(0,
                                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    allocator.Get(),
                                    nullptr,
                                    IID_PPV_ARGS(commandList.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating command list");
    }
    return Status::Ok();
  }

  Status ExecuteCommandList(ID3D12GraphicsCommandList* commandList, UploadSyncPoint sync, uint64_t signalValue) {
    Status syncStatus = QueueUploadSync(sync);
    if (!syncStatus.ok) {
      return syncStatus;
    }
    HRESULT hr = commandList->Close();
    if (FAILED(hr)) {
      return Status::Error("failed closing command list");
    }
    ID3D12CommandList* lists[] = {commandList};
    queue_->ExecuteCommandLists(1, lists);
    hr = queue_->Signal(fence_.Get(), signalValue);
    if (FAILED(hr)) {
      return Status::Error("failed signaling fence");
    }
    fenceValue_ = std::max(fenceValue_, signalValue);
    return Status::Ok();
  }

  Status SignalFenceOnly() {
    const uint64_t targetFence = ++fenceValue_;
    HRESULT hr = queue_->Signal(fence_.Get(), targetFence);
    if (FAILED(hr)) {
      return Status::Error("failed signaling fence");
    }
    if (fence_->GetCompletedValue() < targetFence) {
      hr = fence_->SetEventOnCompletion(targetFence, fenceEvent_);
      if (FAILED(hr)) {
        return Status::Error("failed waiting for fence");
      }
      WaitForSingleObject(fenceEvent_, INFINITE);
    }
    return Status::Ok();
  }

  Status WaitForSubmittedWork() {
    if (fence_->GetCompletedValue() >= fenceValue_) {
      return Status::Ok();
    }
    HRESULT hr = fence_->SetEventOnCompletion(fenceValue_, fenceEvent_);
    if (FAILED(hr)) {
      return Status::Error("failed waiting for fence");
    }
    WaitForSingleObject(fenceEvent_, INFINITE);
    return Status::Ok();
  }

  RenderFrameContext FrameContext() const {
    RenderFrameContext context{};
    context.fence = fence_.Get();
    context.completedFenceValue = fence_ != nullptr ? fence_->GetCompletedValue() : 0;
    context.submissionFenceValue = fenceValue_ + 1;
    context.frameIndex = fenceValue_;
    return context;
  }

  Status CreateOffscreenTarget(uint32_t width, uint32_t height, DXGI_FORMAT format, OffscreenTarget& out) {
    const bool depth = format == DXGI_FORMAT_D32_FLOAT;
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    heapProps.CreationNodeMask = 1;
    heapProps.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clearValue{};
    clearValue.Format = desc.Format;
    if (depth) {
      clearValue.DepthStencil.Depth = 1.0f;
    } else {
      clearValue.Color[3] = 1.0f;
    }

    HRESULT hr = device_->CreateCommittedResource(&heapProps,
                                                  D3D12_HEAP_FLAG_NONE,
                                                  &desc,
                                                  D3D12_RESOURCE_STATE_COMMON,
                                                  &clearValue,
                                                  IID_PPV_ARGS(out.texture.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating offscreen texture");
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(out.heap.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating offscreen descriptor heap");
    }
    out.view = out.heap->GetCPUDescriptorHandleForHeapStart();
    if (depth) {
      device_->CreateDepthStencilView(out.texture.Get(), nullptr, out.view);
    } else {
      device_->CreateRenderTargetView(out.texture.Get(), nullptr, out.view);
    }

    UINT64 totalBytes = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &out.footprint, nullptr, nullptr, &totalBytes);

    D3D12_HEAP_PROPERTIES readbackHeapProps{};
    readbackHeapProps.Type = D3D12_HEAP_TYPE_READBACK;
    readbackHeapProps.CreationNodeMask = 1;
    readbackHeapProps.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC readbackDesc{};
    readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readbackDesc.Width = totalBytes;
    readbackDesc.Height = 1;
    readbackDesc.DepthOrArraySize = 1;
    readbackDesc.MipLevels = 1;
    readbackDesc.SampleDesc.Count = 1;
    readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = device_->CreateCommittedResource(&readbackHeapProps,
                                          D3D12_HEAP_FLAG_NONE,
                                          &readbackDesc,
                                          D3D12_RESOURCE_STATE_COPY_DEST,
                                          nullptr,
                                          IID_PPV_ARGS(out.readback.GetAddressOf()));
    if (FAILED(hr)) {
      return Status::Error("failed creating readback buffer");
    }
    return Status::Ok();
  }

  Status CreateOffscreenFrame(uint32_t width, uint32_t height, OffscreenFrame& out,
                              DXGI_FORMAT colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM, bool outputDepth = false) {
    out = {};
    Status status = CreateOffscreenTarget(width, height, colorFormat, out.color);
    if (!status.ok) {
      return status;
    }
    if (outputDepth) {
      status = CreateOffscreenTarget(width, height, DXGI_FORMAT_D32_FLOAT, out.depth);
      if (!status.ok) {
        return status;
      }
      out.binding.depthTarget = out.depth.texture.Get();
      out.binding.depthDsv = out.depth.view;
      out.binding.depthFormat = DXGI_FORMAT_D32_FLOAT;
      out.binding.depthStateBefore = D3D12_RESOURCE_STATE_COMMON;
      out.binding.depthStateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      out.binding.clearDepth = true;
    }
    out.binding.colorTarget = out.color.texture.Get();
    out.binding.colorRtv = out.color.view;
    out.binding.colorFormat = colorFormat;
    out.binding.colorStateBefore = D3D12_RESOURCE_STATE_COMMON;
    out.binding.colorStateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    out.binding.transitionMode = ResourceTransitionMode::LibraryManaged;
    out.binding.clearColor = true;
    out.binding.clearColorValue[0] = 0.0f;
    out.binding.clearColorValue[1] = 0.0f;
    out.binding.clearColorValue[2] = 0.0f;
    out.binding.clearColorValue[3] = 1.0f;
    out.binding.viewport.TopLeftX = 0.0f;
    out.binding.viewport.TopLeftY = 0.0f;
    out.binding.viewport.Width = static_cast<float>(width);
    out.binding.viewport.Height = static_cast<float>(height);
    out.binding.viewport.MinDepth = 0.0f;
    out.binding.viewport.MaxDepth = 1.0f;
    out.binding.scissor.left = 0;
    out.binding.scissor.top = 0;
    out.binding.scissor.right = static_cast<LONG>(width);
    out.binding.scissor.bottom = static_cast<LONG>(height);
    return Status::Ok();
  }

  void QueueReadback(ID3D12GraphicsCommandList* commandList, const OffscreenTarget& target) {
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = target.texture.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = target.readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = target.footprint;

    commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }

  void QueueColorReadback(ID3D12GraphicsCommandList* commandList, const OffscreenFrame& frame) {
    QueueReadback(commandList, frame.color);
  }

  void QueueColorReadback(const OffscreenFrame& frame) {
    QueueColorReadback(commandList_.Get(), frame);
  }

  template <typename T>
  std::vector<T> ReadbackPixels(const OffscreenTarget& target) const {
    static_assert(sizeof(T) == 1 || sizeof(T) == 4);
    const auto& footprint = target.footprint.Footprint;
    const size_t rowBytes = static_cast<size_t>(footprint.Width) * 4u;
    std::vector<T> pixels(rowBytes * footprint.Height / sizeof(T));
    void* mapped = nullptr;
    const HRESULT hr = target.readback->Map(0, nullptr, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
      return {};
    }
    const uint8_t* src = static_cast<const uint8_t*>(mapped);
    for (uint32_t y = 0; y < footprint.Height; ++y) {
      std::memcpy(pixels.data() + y * rowBytes / sizeof(T), src + static_cast<size_t>(y) * footprint.RowPitch, rowBytes);
    }
    target.readback->Unmap(0, nullptr);
    return pixels;
  }

  std::vector<uint8_t> ReadbackColor(const OffscreenFrame& frame) const {
    return ReadbackPixels<uint8_t>(frame.color);
  }

  HRESULT DeviceRemovedReason() const {
    return device_ != nullptr ? device_->GetDeviceRemovedReason() : E_FAIL;
  }

  std::string DebugMessages() const {
    if (device_ == nullptr) {
      return {};
    }
    std::string out;
    if (ComPtr<ID3D12InfoQueue> infoQueue; SUCCEEDED(device_.As(&infoQueue)) && infoQueue != nullptr) {
      const UINT64 count = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
      const UINT64 begin = count > 12 ? count - 12 : 0;
      for (UINT64 i = begin; i < count; ++i) {
        SIZE_T bytes = 0;
        if (FAILED(infoQueue->GetMessage(i, nullptr, &bytes)) || bytes == 0) {
          continue;
        }
        std::string storage(bytes, '\0');
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(infoQueue->GetMessage(i, message, &bytes)) || message->pDescription == nullptr) {
          continue;
        }
        out += "\n";
        out += message->pDescription;
      }
    }
    if (ComPtr<ID3D12DeviceRemovedExtendedData1> dred; SUCCEEDED(device_.As(&dred)) && dred != nullptr) {
      D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
      if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs)) && breadcrumbs.pHeadAutoBreadcrumbNode != nullptr) {
        out += "\nDRED breadcrumbs:";
        for (const D3D12_AUTO_BREADCRUMB_NODE1* node = breadcrumbs.pHeadAutoBreadcrumbNode; node != nullptr;
             node = node->pNext) {
          out += "\n";
          if (node->pCommandListDebugNameA != nullptr) {
            out += node->pCommandListDebugNameA;
          } else if (node->pCommandQueueDebugNameA != nullptr) {
            out += node->pCommandQueueDebugNameA;
          } else {
            out += "<unnamed>";
          }
          out += " last=";
          out += std::to_string(node->BreadcrumbCount);
          out += "/";
          out += std::to_string(node->pLastBreadcrumbValue != nullptr ? *node->pLastBreadcrumbValue : 0u);
        }
      }
    }
    return out;
  }

  Renderer& renderer() { return renderer_; }
  ID3D12Device* device() const { return device_.Get(); }
  ID3D12CommandQueue* queue() const { return queue_.Get(); }
  ID3D12Fence* fence() const { return fence_.Get(); }
  ID3D12GraphicsCommandList* commandList() const { return commandList_.Get(); }

 private:
  ComPtr<IDXGIFactory6> factory_;
  ComPtr<IDXGIAdapter1> adapter_;
  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12CommandAllocator> allocator_;
  ComPtr<ID3D12GraphicsCommandList> commandList_;
  ComPtr<ID3D12Fence> fence_;
  HANDLE fenceEvent_ = nullptr;
  uint64_t fenceValue_ = 0;
  D3D12Context context_;
  Renderer renderer_;
};

struct SortCounts {
  uint32_t attempted;
  uint32_t committed;
  uint32_t counterPad[2];
  uint32_t pairCount;
  uint32_t visibleCount;
  uint32_t visibleBlocks;
  uint32_t sortPassCount;
  uint32_t sortCount;
  uint32_t oneSweepPartitions;
  uint32_t oneSweepGlobalHistPartitions;
  uint32_t packDispatchCount;
  std::array<uint32_t, 4> keys;
  std::array<uint32_t, 4> values;
  std::array<uint32_t, 4> indices;
};
static_assert(offsetof(SortCounts, pairCount) == 16);
static_assert(offsetof(SortCounts, keys) == 48);
static_assert(offsetof(SortCounts, values) == 64);
static_assert(offsetof(SortCounts, indices) == 80);

struct SortCountSamples {
  SortCounts afterPrepare;
  SortCounts beforeSort;
  SortCounts afterSort;
  SortCounts overflow;
  SortCounts zeroCapacity;
};

class SortCountProbe final : public ISortBackend {
 public:
  void Initialize(ID3D12Device* device) {
    REQUIRE(SUCCEEDED(device->CreateRootSignature(0, kCSCaptureSortCounts, sizeof(kCSCaptureSortCounts),
                                                 IID_PPV_ARGS(root_.GetAddressOf()))));
    auto createPipeline = [&](const auto& shader, ComPtr<ID3D12PipelineState>& pso) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = root_.Get();
      desc.CS = {shader, sizeof(shader)};
      REQUIRE(SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()))));
    };
    createPipeline(kCSCaptureSortCounts, capturePso_);
    createPipeline(kCSTestSortPairCapacity, capacityPso_);
    createPipeline(embedded::kCSBuildSortMeta, sortMetaPso_);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(SortCounts);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                       nullptr, IID_PPV_ARGS(snapshot_.GetAddressOf()))));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    desc.Width = sizeof(SortCountSamples);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(readback_.GetAddressOf()))));
  }

  void Capture(const RenderHookContext& context) {
    const size_t offset = context.stage == RenderHookStage::AfterPrepare ? offsetof(SortCountSamples, afterPrepare)
                                                                        : offsetof(SortCountSamples, afterSort);
    Capture(context.commandList, context.resources->visibleCounter, context.resources->sortMeta,
            context.resources->sortedSceneIndices, offset);
  }

  void TestCapacity(ID3D12GraphicsCommandList* list, uint32_t limit) {
    const D3D12_GPU_VIRTUAL_ADDRESS address = snapshot_->GetGPUVirtualAddress();
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(capacityPso_.Get());
    list->SetComputeRoot32BitConstant(0, limit, 0);
    list->SetComputeRootUnorderedAccessView(1, address + offsetof(SortCounts, keys));
    list->SetComputeRootUnorderedAccessView(2, address + offsetof(SortCounts, values));
    list->SetComputeRootUnorderedAccessView(3, address);
    list->Dispatch(1, 1, 1);
    CopySnapshot(list, offsetof(SortCountSamples, afterPrepare));
    Rebuild(list, limit, offsetof(SortCountSamples, beforeSort));
  }

  Status Sort(const SortDispatchContext& context, SortDispatchResult& result) override {
    Capture(context.commandList, context.visibleCounter, context.sortMeta, context.primaryValues,
            offsetof(SortCountSamples, beforeSort));
    capacity = context.sortEntryCapacity;
    // The renderer allocates room for every splat. Run the same shader on a private copy with smaller capacities.
    Rebuild(context.commandList, capacity - 1u, offsetof(SortCountSamples, overflow));
    Rebuild(context.commandList, 0u, offsetof(SortCountSamples, zeroCapacity));
    // All splats in the test scene have the same depth.
    result.backend = SortBackend::Custom;
    return Status::Ok();
  }

  SortCountSamples Readback() const {
    SortCountSamples samples{};
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(readback_->Map(0, nullptr, &mapped)));
    std::memcpy(&samples, mapped, sizeof(samples));
    const D3D12_RANGE writtenRange{0, 0};
    readback_->Unmap(0, &writtenRange);
    return samples;
  }

  uint32_t capacity = 0;

 private:
  void Capture(ID3D12GraphicsCommandList* list, const GpuBufferView& counter, const GpuBufferView& meta,
               const GpuBufferView& indices, size_t offset) {
    CHECK(counter.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(meta.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(indices.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(capturePso_.Get());
    list->SetComputeRootUnorderedAccessView(1, counter.gpuVirtualAddress);
    list->SetComputeRootUnorderedAccessView(2, meta.gpuVirtualAddress);
    list->SetComputeRootUnorderedAccessView(3, snapshot_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(4, indices.gpuVirtualAddress);
    list->Dispatch(1, 1, 1);
    CopySnapshot(list, offset);
  }

  void Rebuild(ID3D12GraphicsCommandList* list, uint32_t limit, size_t offset) {
    const uint32_t constants[8] = {limit, 512u, 4u, 7680u, 32768u, 28u, 256u, 0u};
    const D3D12_GPU_VIRTUAL_ADDRESS address = snapshot_->GetGPUVirtualAddress();
    list->SetPipelineState(sortMetaPso_.Get());
    list->SetComputeRoot32BitConstants(0, 8, constants, 0);
    list->SetComputeRootUnorderedAccessView(1, address);
    list->SetComputeRootUnorderedAccessView(2, address + offsetof(SortCounts, pairCount));
    list->SetComputeRootUnorderedAccessView(3, address + offsetof(SortCounts, keys));
    list->SetComputeRootUnorderedAccessView(4, address + offsetof(SortCounts, values));
    list->Dispatch(1, 1, 1);
    CopySnapshot(list, offset);
  }

  void CopySnapshot(ID3D12GraphicsCommandList* list, size_t offset) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = snapshot_.Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback_.Get(), offset, snapshot_.Get(), 0, sizeof(SortCounts));
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
  }

  ComPtr<ID3D12RootSignature> root_;
  ComPtr<ID3D12PipelineState> capturePso_;
  ComPtr<ID3D12PipelineState> capacityPso_;
  ComPtr<ID3D12PipelineState> sortMetaPso_;
  ComPtr<ID3D12Resource> snapshot_;
  ComPtr<ID3D12Resource> readback_;
};

Gaussian MakeGaussian(const Vec3& position, float r, float g, float b) {
  Gaussian gaussian{};
  gaussian.position = position;
  gaussian.scale = {0.18f, 0.18f, 0.18f};
  gaussian.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
  gaussian.opacity = 1.0f;
  gaussian.sh[0] = (r - 0.5f) / kShC0;
  gaussian.sh[16] = (g - 0.5f) / kShC0;
  gaussian.sh[32] = (b - 0.5f) / kShC0;
  return gaussian;
}

Scene MakeTinyScene() {
  Scene scene{};
  GaussianSet set{};
  set.name = "tiny";
  set.gaussians.push_back(MakeGaussian({-0.2f, 0.0f, 2.5f}, 1.0f, 0.2f, 0.2f));
  set.gaussians.push_back(MakeGaussian({0.2f, 0.0f, 2.8f}, 0.2f, 1.0f, 0.2f));
  scene.splatSets.push_back(std::move(set));
  return scene;
}

Scene MakeDirectionalShScene() {
  Scene scene{};
  GaussianSet set{};
  set.name = "directional-sh";
  const float directional = (0.5f - 1.25f) / kShC1;
  auto addGaussian = [&](const Vec3& position) {
    Gaussian gaussian = MakeGaussian(position, 1.25f, 1.25f, 1.25f);
    gaussian.scale = {0.45f, 0.45f, 0.45f};
    gaussian.opacity = 8.0f;
    gaussian.sh[2] = directional;
    gaussian.sh[18] = directional;
    gaussian.sh[34] = directional;
    set.gaussians.push_back(gaussian);
  };
  addGaussian({-0.2f, 0.0f, 2.5f});
  addGaussian({0.2f, 0.0f, 2.8f});
  scene.splatSets.push_back(std::move(set));
  return scene;
}

Scene MakeAnisotropicScene() {
  Scene scene{};
  GaussianSet set{};
  set.name = "anisotropic";
  auto addGaussian = [&](const Vec3& position, float angle) {
    Gaussian gaussian = MakeGaussian(position, 0.8f, 0.5f, 0.2f);
    gaussian.scale = {0.08f, 0.35f, 0.65f};
    gaussian.rotation = {0.0f, std::sin(angle * 0.5f), 0.0f, std::cos(angle * 0.5f)};
    set.gaussians.push_back(gaussian);
  };
  addGaussian({-0.25f, 0.1f, 2.5f}, 0.75f);
  addGaussian({0.35f, -0.15f, 3.0f}, -0.6f);
  scene.splatSets.push_back(std::move(set));
  return scene;
}

Scene MakeSceneWithColor(float x, float r, float g, float b) {
  Scene scene{};
  GaussianSet set{};
  set.name = "color";
  Gaussian a = MakeGaussian({x, 0.0f, 2.6f}, r, g, b);
  a.scale = {0.45f, 0.45f, 0.45f};
  Gaussian b0 = MakeGaussian({x + 0.18f, 0.08f, 2.9f}, b, r, g);
  b0.scale = {0.35f, 0.35f, 0.35f};
  set.gaussians.push_back(a);
  set.gaussians.push_back(b0);
  scene.splatSets.push_back(std::move(set));
  return scene;
}

RenderInput MakeRenderInput(uint32_t width, uint32_t height) {
  RenderInput input{};
  input.view = LookAt({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f});
  input.proj = Perspective(1.0f, static_cast<float>(width) / static_cast<float>(height), 0.01f, 100.0f);
  input.cameraPosition = {0.0f, 0.0f, 0.0f};
  input.viewportWidth = width;
  input.viewportHeight = height;
  input.settings.fastCulling = true;
  input.settings.antialiasing = false;
  input.settings.gaussianScalingModifier = 1.25f;
  return input;
}

size_t CountNonZeroPixels(const std::vector<uint8_t>& pixels) {
  size_t nonZero = 0;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    if (pixels[i] != 0 || pixels[i + 1] != 0 || pixels[i + 2] != 0) {
      ++nonZero;
    }
  }
  return nonZero;
}

bool ImagesDiffer(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  if (a.size() != b.size()) {
    return true;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] != b[i]) {
      return true;
    }
  }
  return false;
}

}  

TEST_CASE("Renderer default handles and settings are safe") {
  UploadedSceneHandle sceneHandle{};
  UploadedChunkHandle chunkHandle{};
  SceneMutationToken mutationToken{};
  SceneAccessInfo accessInfo{};
  RenderSettings settings{};

  CHECK_FALSE(sceneHandle.IsValid());
  CHECK_FALSE(chunkHandle.IsValid());
  CHECK_FALSE(mutationToken.IsValid());
  CHECK_FALSE(accessInfo.readyToRender);
  CHECK(settings.fastCulling);
  CHECK(settings.antialiasing);
}

TEST_CASE("Renderer public APIs fail cleanly before initialization") {
  Renderer renderer;
  UploadedSceneHandle sceneHandle{};
  UploadedChunkHandle chunkHandle{};
  SceneMutationToken token{};
  Scene scene = MakeTinyScene();
  GaussianSet chunk = scene.splatSets.front();
  UploadedSceneInfo sceneInfo{};
  UploadedChunkInfo chunkInfo{};
  SceneAccessInfo accessInfo{};
  UploadedSceneGpuResources gpuResources{};
  std::vector<UploadedChunkHandle> chunks;
  RenderPreparationResult preparation{};
  RenderResult result{};
  RenderTargetBinding target{};
  RenderInput input = MakeRenderInput(16, 16);

  CHECK_FALSE(renderer.CreateUploadedScene(sceneHandle).ok);
  CHECK_FALSE(renderer.CreateUploadedScene(scene, sceneHandle).ok);
  CHECK_FALSE(renderer.UpdateUploadedScene(sceneHandle, scene).ok);
  CHECK_FALSE(renderer.UpdateUploadedScene(token, scene).ok);
  CHECK_FALSE(renderer.DestroyUploadedScene(sceneHandle).ok);
  CHECK_FALSE(renderer.GetSceneAccessInfo(sceneHandle, accessInfo).ok);
  CHECK_FALSE(renderer.GetUploadedSceneInfo(sceneHandle, sceneInfo).ok);
  CHECK_FALSE(renderer.GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK_FALSE(renderer.GetUploadedSceneGpuResources(sceneHandle, RenderFrameContext{}, gpuResources).ok);
  CHECK_FALSE(renderer.AcquireUploadedSceneGpuResources(sceneHandle, RenderFrameContext{}, gpuResources).ok);
  CHECK_FALSE(renderer.PrepareSceneForRender(sceneHandle, input, RenderFrameContext{}, &preparation).ok);
  CHECK_FALSE(renderer.BeginSceneMutation(sceneHandle, token).ok);
  CHECK_FALSE(renderer.EndSceneMutation(token).ok);
  CHECK_FALSE(renderer.GetUploadedSceneChunks(sceneHandle, chunks).ok);
  CHECK_FALSE(renderer.AddUploadedChunk(sceneHandle, chunk, chunkHandle).ok);
  CHECK_FALSE(renderer.AddUploadedChunk(token, chunk, chunkHandle).ok);
  CHECK_FALSE(renderer.UpdateUploadedChunk(sceneHandle, chunkHandle, chunk).ok);
  CHECK_FALSE(renderer.UpdateUploadedChunk(token, chunkHandle, chunk).ok);
  CHECK_FALSE(renderer.RemoveUploadedChunk(sceneHandle, chunkHandle).ok);
  CHECK_FALSE(renderer.RemoveUploadedChunk(token, chunkHandle).ok);
  CHECK_FALSE(renderer.SetUploadedChunkEnabled(sceneHandle, chunkHandle, true).ok);
  CHECK_FALSE(renderer.SetUploadedChunkEnabled(token, chunkHandle, true).ok);
  CHECK_FALSE(renderer.SetUploadedChunkScalingModifier(sceneHandle, chunkHandle, 1.0f).ok);
  CHECK_FALSE(renderer.SetUploadedChunkScalingModifier(token, chunkHandle, 1.0f).ok);
  CHECK_FALSE(renderer.Render(nullptr, target, sceneHandle, input, RenderFrameContext{}, result).ok);
  CHECK_FALSE(renderer.Render(nullptr, target, sceneHandle, input, AdvancedRenderOptions{}, RenderFrameContext{}, result).ok);
  CHECK_FALSE(renderer.IsUploadedSceneValid(sceneHandle));
  CHECK_FALSE(renderer.IsUploadedChunkValid(sceneHandle, chunkHandle));
}

TEST_CASE("Renderer handles empty scenes and chunk operations") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(sceneHandle).ok);
  REQUIRE(sceneHandle.IsValid());

  UploadedSceneInfo sceneInfo{};
  REQUIRE(harness.renderer().GetUploadedSceneInfo(sceneHandle, sceneInfo).ok);
  CHECK(sceneInfo.chunkCount == 0u);

  RenderPreparationResult preparation{};
  RenderResult renderResult{};
  const RenderInput input = MakeRenderInput(64, 64);
  const RenderFrameContext frameContext = harness.FrameContext();
  CHECK(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);
  REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
  harness.QueueColorReadback(frame);
  REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
  CHECK_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

  GaussianSet chunk = MakeTinyScene().splatSets.front();
  UploadedChunkHandle chunkHandle{};
  REQUIRE(harness.renderer().AddUploadedChunk(sceneHandle, chunk, chunkHandle).ok);
  CHECK(chunkHandle.IsValid());
  CHECK(harness.renderer().IsUploadedChunkValid(sceneHandle, chunkHandle));

  UploadedChunkInfo chunkInfo{};
  REQUIRE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK(chunkInfo.visible);
  CHECK(chunkInfo.scalingModifier == doctest::Approx(1.0f));

  std::vector<UploadedChunkHandle> chunkHandles;
  REQUIRE(harness.renderer().GetUploadedSceneChunks(sceneHandle, chunkHandles).ok);
  CHECK(chunkHandles.size() == 1u);

  REQUIRE(harness.renderer().SetUploadedChunkScalingModifier(sceneHandle, chunkHandle, 0.75f).ok);
  REQUIRE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK(chunkInfo.scalingModifier == doctest::Approx(0.75f));
  REQUIRE(harness.renderer().SetUploadedChunkEnabled(sceneHandle, chunkHandle, false).ok);
  REQUIRE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK_FALSE(chunkInfo.visible);
  REQUIRE(harness.renderer().SetUploadedChunkEnabled(sceneHandle, chunkHandle, true).ok);
  REQUIRE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK(chunkInfo.visible);
  CHECK_FALSE(harness.renderer().UpdateUploadedChunk(sceneHandle, UploadedChunkHandle{chunkHandle.value + 1000u}, chunk).ok);
  REQUIRE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  CHECK(chunkInfo.visible);
  CHECK(chunkInfo.scalingModifier == doctest::Approx(0.75f));

  constexpr size_t oversizedChunkCount =
      static_cast<size_t>((64ull * 1024ull * 1024ull) / ((static_cast<uint64_t>(sizeof(Gaussian)) + sizeof(Vec3)) * 3ull)) + 1u;
  GaussianSet oversizedChunk = chunk;
  oversizedChunk.gaussians.assign(oversizedChunkCount, chunk.gaussians.front());
  UploadedChunkHandle oversizedHandle{};
  Status oversizedStatus = harness.renderer().AddUploadedChunk(sceneHandle, oversizedChunk, oversizedHandle);
  CHECK_FALSE(oversizedStatus.ok);
  CHECK(oversizedStatus.message == "chunk has too many gaussians");
  CHECK_FALSE(oversizedHandle.IsValid());
  oversizedStatus = harness.renderer().UpdateUploadedChunk(sceneHandle, chunkHandle, oversizedChunk);
  CHECK_FALSE(oversizedStatus.ok);
  CHECK(oversizedStatus.message == "chunk has too many gaussians");
  REQUIRE(harness.renderer().GetUploadedSceneChunks(sceneHandle, chunkHandles).ok);
  CHECK(chunkHandles.size() == 1u);

  CHECK_FALSE(harness.renderer().RemoveUploadedChunk(sceneHandle, UploadedChunkHandle{chunkHandle.value + 1000u}).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkEnabled(sceneHandle, UploadedChunkHandle{chunkHandle.value + 1000u}, true).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkScalingModifier(sceneHandle, UploadedChunkHandle{chunkHandle.value + 1000u}, 1.0f).ok);
  REQUIRE(harness.renderer().RemoveUploadedChunk(sceneHandle, chunkHandle).ok);
  CHECK_FALSE(harness.renderer().IsUploadedChunkValid(sceneHandle, chunkHandle));
  CHECK_FALSE(harness.renderer().GetUploadedChunkInfo(sceneHandle, chunkHandle, chunkInfo).ok);
  REQUIRE(harness.renderer().GetUploadedSceneChunks(sceneHandle, chunkHandles).ok);
  CHECK(chunkHandles.empty());
  REQUIRE(harness.renderer().GetUploadedSceneInfo(sceneHandle, sceneInfo).ok);
  CHECK(sceneInfo.chunkCount == 0u);
  CHECK(sceneInfo.gaussianCount == 0u);
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer mutation tokens expire after EndSceneMutation") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  std::vector<UploadedChunkHandle> chunks;
  Scene scene = MakeTinyScene();
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle, &chunks).ok);
  REQUIRE(chunks.size() == 1u);

  SceneMutationToken token{};
  REQUIRE(harness.renderer().BeginSceneMutation(sceneHandle, token).ok);
  REQUIRE(harness.renderer().EndSceneMutation(token).ok);

  UploadedChunkHandle added{};
  CHECK_FALSE(harness.renderer().AddUploadedChunk(token, scene.splatSets.front(), added).ok);
  CHECK_FALSE(added.IsValid());
  CHECK_FALSE(harness.renderer().UpdateUploadedScene(token, scene).ok);
  CHECK_FALSE(harness.renderer().UpdateUploadedChunk(token, chunks.front(), scene.splatSets.front()).ok);
  CHECK_FALSE(harness.renderer().RemoveUploadedChunk(token, chunks.front()).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkEnabled(token, chunks.front(), false).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkScalingModifier(token, chunks.front(), 0.5f).ok);
  CHECK_FALSE(harness.renderer().DestroyUploadedScene(token).ok);

  UploadedSceneInfo sceneInfo{};
  REQUIRE(harness.renderer().GetUploadedSceneInfo(sceneHandle, sceneInfo).ok);
  CHECK(sceneInfo.chunkCount == 1u);
  CHECK(sceneInfo.gaussianCount == 2u);

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer chunk handles are scoped to their uploaded scene") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  Scene sceneA = MakeTinyScene();
  Scene sceneB = MakeSceneWithColor(0.3f, 0.1f, 0.4f, 1.0f);
  UploadedSceneHandle sceneAHandle{};
  UploadedSceneHandle sceneBHandle{};
  std::vector<UploadedChunkHandle> chunksA;
  std::vector<UploadedChunkHandle> chunksB;
  REQUIRE(harness.renderer().CreateUploadedScene(sceneA, sceneAHandle, &chunksA).ok);
  REQUIRE(harness.renderer().CreateUploadedScene(sceneB, sceneBHandle, &chunksB).ok);
  REQUIRE(chunksA.size() == 1u);
  REQUIRE(chunksB.size() == 1u);

  CHECK(harness.renderer().IsUploadedChunkValid(sceneAHandle, chunksA.front()));
  CHECK(harness.renderer().IsUploadedChunkValid(sceneBHandle, chunksB.front()));
  CHECK_FALSE(harness.renderer().IsUploadedChunkValid(sceneBHandle, chunksA.front()));

  UploadedChunkInfo chunkInfo{};
  CHECK_FALSE(harness.renderer().GetUploadedChunkInfo(sceneBHandle, chunksA.front(), chunkInfo).ok);
  CHECK_FALSE(harness.renderer().UpdateUploadedChunk(sceneBHandle, chunksA.front(), sceneB.splatSets.front()).ok);
  CHECK_FALSE(harness.renderer().RemoveUploadedChunk(sceneBHandle, chunksA.front()).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkEnabled(sceneBHandle, chunksA.front(), false).ok);
  CHECK_FALSE(harness.renderer().SetUploadedChunkScalingModifier(sceneBHandle, chunksA.front(), 0.5f).ok);

  UploadedSceneInfo sceneInfo{};
  REQUIRE(harness.renderer().GetUploadedSceneInfo(sceneAHandle, sceneInfo).ok);
  CHECK(sceneInfo.chunkCount == 1u);
  CHECK(sceneInfo.gaussianCount == 2u);
  REQUIRE(harness.renderer().GetUploadedSceneInfo(sceneBHandle, sceneInfo).ok);
  CHECK(sceneInfo.chunkCount == 1u);
  CHECK(sceneInfo.gaussianCount == 2u);

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneAHandle).ok);
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneBHandle).ok);
}

TEST_CASE("Renderer rejects stale and invalid frame contexts") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  const RenderInput input = MakeRenderInput(64, 64);
  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);

  auto expectRejected = [&](const RenderFrameContext& frameContext) {
    RenderPreparationResult preparation{};
    CHECK_FALSE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
    RenderResult renderResult{};
    CHECK_FALSE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
  };

  RenderFrameContext missingFence = harness.FrameContext();
  missingFence.fence = nullptr;
  expectRejected(missingFence);

  RenderFrameContext missingSubmission = harness.FrameContext();
  missingSubmission.submissionFenceValue = 0;
  expectRejected(missingSubmission);

  ComPtr<ID3D12Fence> otherFence;
  REQUIRE(SUCCEEDED(harness.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(otherFence.GetAddressOf()))));
  RenderFrameContext wrongFence = harness.FrameContext();
  wrongFence.fence = otherFence.Get();
  expectRejected(wrongFence);

  RenderFrameContext stale = harness.FrameContext();
  REQUIRE(harness.SignalFenceOnly().ok);
  stale.completedFenceValue = stale.submissionFenceValue;
  expectRejected(stale);
}

TEST_CASE("Renderer rejects reused in-flight submission fence values") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  const RenderInput input = MakeRenderInput(64, 64);
  RenderFrameContext frameContext = harness.FrameContext();
  frameContext.submissionFenceValue = 2;

  RenderPreparationResult preparation{};
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);

  RenderResult renderResult{};
  REQUIRE(harness.renderer().Render(harness.commandList(),
                                    frame.binding,
                                    sceneHandle,
                                    input,
                                    frameContext,
                                    renderResult)
              .ok);
  CHECK(renderResult.submission.submissionRequired);

  RenderFrameContext duplicate = frameContext;
  duplicate.frameIndex++;
  RenderResult duplicateResult{};
  CHECK_FALSE(harness.renderer().Render(harness.commandList(),
                                        frame.binding,
                                        sceneHandle,
                                        input,
                                        duplicate,
                                        duplicateResult)
                  .ok);

  RenderFrameContext decreasing = frameContext;
  decreasing.submissionFenceValue--;
  decreasing.frameIndex += 2;
  UploadedSceneGpuResources resources{};
  CHECK_FALSE(harness.renderer().AcquireUploadedSceneGpuResources(sceneHandle, decreasing, resources).ok);

  REQUIRE(harness.ExecuteCommandList(harness.commandList(),
                                     renderResult.submission.uploadSyncPoint,
                                     frameContext.submissionFenceValue)
              .ok);
  REQUIRE(harness.WaitForSubmittedWork().ok);
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer renders one uploaded scene across queued frames") {
  RenderHarness harness;
  RendererConfig config{};
  config.projectionBufferBudgetBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  const Status init = harness.Initialize(config);
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);

  constexpr size_t kQueuedFrameCount = 3;
  std::array<OffscreenFrame, kQueuedFrameCount> frames{};
  std::array<ComPtr<ID3D12CommandAllocator>, kQueuedFrameCount> allocators{};
  std::array<ComPtr<ID3D12GraphicsCommandList>, kQueuedFrameCount> commandLists{};
  std::array<RenderSubmissionInfo, kQueuedFrameCount> submissions{};

  // Record all three cameras before the direct queue can finish the first one.
  for (size_t i = 0; i < frames.size(); ++i) {
    RenderFrameContext frameContext = harness.FrameContext();
    frameContext.frameIndex = i;
    frameContext.submissionFenceValue += i;
    RenderInput input = MakeRenderInput(64, 64);
    input.frameIndex = frameContext.frameIndex;
    input.settings.outputDepth = true;
    input.view.m[3] = static_cast<float>(i) - 1.0f;

    RenderPreparationResult preparation{};
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
    CHECK(preparation.stats.gaussiansTotal == 2u);

    REQUIRE(harness.CreateOffscreenFrame(64, 64, frames[i], DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
    REQUIRE(harness.CreateCommandList(allocators[i], commandLists[i]).ok);

    RenderResult renderResult{};
    REQUIRE(harness.renderer().Render(commandLists[i].Get(), frames[i].binding, sceneHandle, input, frameContext, renderResult).ok);
    CHECK(renderResult.submission.submissionRequired);
    CHECK(renderResult.stats.projectionBufferBytes == config.projectionBufferBudgetBytes);
    submissions[i] = renderResult.submission;

    harness.QueueColorReadback(commandLists[i].Get(), frames[i]);
    harness.QueueReadback(commandLists[i].Get(), frames[i].depth);
  }
  for (size_t i = 0; i < frames.size(); ++i) {
    REQUIRE(harness.ExecuteCommandList(commandLists[i].Get(), submissions[i].uploadSyncPoint, i + 1u).ok);
  }

  REQUIRE(harness.WaitForSubmittedWork().ok);
  CHECK_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

  for (size_t i = 0; i < frames.size(); ++i) {
    const auto pixels = harness.ReadbackColor(frames[i]);
    const auto depth = harness.ReadbackPixels<float>(frames[i].depth);
    REQUIRE(pixels.size() == 64u * 64u * 4u);
    REQUIRE(depth.size() == 64u * 64u);
    for (size_t j = 0; j < frames.size(); ++j) {
      const size_t pixel = 32u * 64u + 10u + 22u * j;
      CHECK((depth[pixel] < 1.0f) == (i == j));
      CHECK((pixels[pixel * 4u] > 0u) == (i == j));
    }
  }

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Raster reuses sparse scene indices through a custom sort and chunk updates") {
  class ReversePair : public ISortBackend {
   public:
    Status Sort(const SortDispatchContext& context, SortDispatchResult& result) override {
      auto* list = context.commandList;
      D3D12_RESOURCE_BARRIER barriers[2]{};
      barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[0].Transition.pResource = context.primaryValues.resource;
      barriers[0].Transition.StateBefore = context.primaryValues.state;
      barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[1].Transition.pResource = context.secondaryValues.resource;
      barriers[1].Transition.StateBefore = context.secondaryValues.state;
      barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      list->ResourceBarrier(2, barriers);
      list->CopyBufferRegion(context.secondaryValues.resource, 0, context.primaryValues.resource, 4, 4);
      list->CopyBufferRegion(context.secondaryValues.resource, 4, context.primaryValues.resource, 0, 4);
      for (auto& barrier : barriers) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      }
      list->ResourceBarrier(2, barriers);
      result.backend = SortBackend::Custom;
      result.sortedBuffer = SortBufferSelection::Secondary;
      result.emittedSortEntryCount = 2;
      return Status::Ok();
    }
  } reverse;

  RenderHarness harness;
  REQUIRE(harness.Initialize().ok);
  SortCountProbe probe;
  probe.Initialize(harness.device());
  RenderHooks hooks{};
  hooks.afterPrepare = [&](const RenderHookContext& context) { probe.Capture(context); };
  hooks.afterSort = hooks.afterPrepare;
  AdvancedRenderOptions options{};
  options.sortBackend = &reverse;
  options.hooks = &hooks;
  RenderInput input = MakeRenderInput(65, 65);
  input.settings.outputDepth = true;

  // Leave two live splats beyond the first 64 KiB of projection storage.
  constexpr uint64_t page = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  constexpr uint32_t offset = page / renderer_internal::kRasterGaussianStride;
  Scene scene{};
  scene.splatSets.resize(2);
  scene.splatSets[0].gaussians.resize(offset, MakeGaussian({0, 0, 3}, 1, 1, 1));
  scene.splatSets[1].gaussians = {MakeGaussian({0, 0, 2}, 1, 0, 0), MakeGaussian({0, 0, 3}, 0, 0, 1)};
  auto renderPair = [&](uint64_t budget) {
    GaussianRasterPipeline raster;
    RendererConfig config{};
    config.projectionBufferBudgetBytes = budget;
    REQUIRE(raster.Initialize(harness.device(), harness.queue(), harness.fence(), nullptr, nullptr, config).ok);
    REQUIRE(raster.CreateOrUpdateScene(1, scene, {1, 2}).ok);
    REQUIRE(raster.RemoveChunk(1, 1).ok);
    auto render = [&]() {
      const auto context = harness.FrameContext();
      OffscreenFrame frame{};
      REQUIRE(harness.CreateOffscreenFrame(65, 65, frame, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
      REQUIRE(harness.ResetCommandList().ok);
      RenderResult result{};
      FrameStats stats{};
      uint64_t cutoff = 0;
      REQUIRE(raster.Render(harness.commandList(), frame.binding, 1, {}, input, stats, &options, &result, &context, cutoff).ok);
      harness.QueueColorReadback(frame);
      harness.QueueReadback(harness.commandList(), frame.depth);
      REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
      REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
      CHECK(stats.projectionBufferBytes == (budget >= 2 * page ? 2 * page : 0u));
      CHECK(result.resources.sortBackend == SortBackend::Custom);
      const auto samples = probe.Readback();
      REQUIRE(samples.afterPrepare.committed == 2u);
      CHECK(samples.afterPrepare.indices[0] == offset);
      CHECK(samples.afterPrepare.indices[1] == offset + 1u);
      CHECK(samples.afterSort.indices[0] == offset + 1u);
      CHECK(samples.afterSort.indices[1] == offset);
      return FramePixels{harness.ReadbackColor(frame), harness.ReadbackPixels<float>(frame.depth)};
    };

    auto first = render();
    GaussianSet updated = scene.splatSets[1];
    updated.gaussians[0] = MakeGaussian({0, 0, 1}, 0, 1, 0);
    REQUIRE(raster.UpdateChunk(1, 2, updated).ok);
    auto second = render();
    constexpr size_t center = 32u * 65u + 32u;
    REQUIRE(first.color.size() == 65u * 65u * 4u);
    REQUIRE(second.color.size() == first.color.size());
    REQUIRE(first.depth.size() == 65u * 65u);
    REQUIRE(second.depth.size() == first.depth.size());
    CHECK(first.color[center * 4u] > first.color[center * 4u + 2u]);
    CHECK(second.color[center * 4u + 1u] > second.color[center * 4u + 2u]);
    CHECK(second.depth[center] < first.depth[center]);
    REQUIRE(raster.Shutdown().ok);
    return std::make_pair(std::move(first), std::move(second));
  };

  const auto fallback = renderPair(0);
  CHECK(renderPair(2 * page - 1) == fallback);
  CHECK(renderPair(2 * page) == fallback);
}

TEST_CASE("Raster defers projection buffer growth until a failed render has finished on the queue") {
  RenderHarness harness;
  REQUIRE(harness.Initialize().ok);
  GaussianRasterPipeline raster;
  RendererConfig config{};
  config.projectionBufferBudgetBytes = 2u * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  REQUIRE(raster.Initialize(harness.device(), harness.queue(), harness.fence(), nullptr, nullptr, config).ok);
  Scene large = MakeTinyScene();
  large.splatSets[0].gaussians.resize(1025, MakeGaussian({0, 0, -2}, 1, 1, 1));
  REQUIRE(raster.CreateOrUpdateScene(1, MakeTinyScene(), {1}).ok);
  REQUIRE(raster.CreateOrUpdateScene(2, large, {1}).ok);

  RenderInput input = MakeRenderInput(64, 64);
  input.settings.outputDepth = true;
  uint64_t cutoff = 0;
  RenderHooks hooks{};
  hooks.afterPrepare = [](const RenderHookContext&) { throw std::runtime_error("forced prepare hook failure"); };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;
  OffscreenFrame first{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, first, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  REQUIRE(harness.CreateCommandList(allocator, list).ok);
  const auto context = harness.FrameContext();
  RenderResult failed{};
  FrameStats stats{};
  REQUIRE_FALSE(raster.Render(list.Get(), first.binding, 1, {}, input, stats, &options, &failed, &context, cutoff).ok);
  REQUIRE(failed.submission.submissionRequired);
  REQUIRE(stats.projectionBufferBytes == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);

  auto renderLarge = [&](bool pending) {
    auto next = harness.FrameContext();
    if (pending) {
      ++next.submissionFenceValue;
    }
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(64, 64, frame, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
    REQUIRE(harness.ResetCommandList().ok);
    FrameStats largeStats{};
    RenderResult result{};
    REQUIRE(raster.Render(harness.commandList(), frame.binding, 2, {}, input, largeStats, nullptr, &result, &next, cutoff).ok);
    CHECK(largeStats.projectionBufferBytes == (pending ? 0u : config.projectionBufferBudgetBytes));
    harness.QueueColorReadback(frame);
    harness.QueueReadback(harness.commandList(), frame.depth);
    if (pending) {
      REQUIRE(harness.ExecuteCommandList(list.Get(), failed.submission.uploadSyncPoint, context.submissionFenceValue).ok);
    }
    REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
    REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
    return FramePixels{harness.ReadbackColor(frame), harness.ReadbackPixels<float>(frame.depth)};
  };
  const auto fallback = renderLarge(true);
  REQUIRE(CountNonZeroPixels(fallback.color) > 0u);
  CHECK(renderLarge(false) == fallback);
  REQUIRE(raster.Shutdown().ok);
}

TEST_CASE("OneSweep sorts unsigned keys and preserves equal-key payload order across partitions") {
  RenderHarness harness;
  const Status init = harness.InitializeDevice();
  REQUIRE_MESSAGE(init.ok, init.message);
  OneSweepDeviceInfo info{};
  const Status query = QueryOneSweepDeviceInfo(harness.device(), info);
  REQUIRE_MESSAGE(query.ok, query.message);

  auto buffer = [&](uint64_t bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (type == D3D12_HEAP_TYPE_DEFAULT) {
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    ComPtr<ID3D12Resource> resource;
    REQUIRE(SUCCEEDED(harness.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                               IID_PPV_ARGS(resource.GetAddressOf()))));
    return resource;
  };

  auto checkSort = [&](const OneSweep& sort, uint32_t count) {
    CAPTURE(count);
    const uint64_t bytes = count * sizeof(uint32_t);
    const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    const auto source = D3D12_RESOURCE_STATE_COPY_SOURCE;
    auto keys = buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, dest);
    auto values = buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, dest);
    auto keyTemp = buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, uav);
    auto valueTemp = buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, uav);
    const uint64_t histogramBytes = 4 * 256 * sizeof(uint32_t);
    auto pass = buffer(histogramBytes * sort.MaxPartitionsForElementCount(count), D3D12_HEAP_TYPE_DEFAULT, uav);
    auto global = buffer(histogramBytes, D3D12_HEAP_TYPE_DEFAULT, uav);
    auto index = buffer(4 * sizeof(uint32_t), D3D12_HEAP_TYPE_DEFAULT, uav);
    auto upload = buffer(2 * bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(2 * bytes, D3D12_HEAP_TYPE_READBACK, dest);

    // Include repeated keys across all four digits and real keys equal to the padding sentinel.
    std::vector<std::pair<uint32_t, uint32_t>> expected(count);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
    auto* input = static_cast<uint32_t*>(mapped);
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t key = i % 17 == 0 ? 0xffffffffu : (i % 1021u) * 0x9e3779b9u;
      const uint32_t payload = i ^ 0xabcdef01u;
      input[i] = key;
      input[count + i] = payload;
      expected[i] = {key, payload};
    }
    upload->Unmap(0, nullptr);
    std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) {
      return a.first < b.first;
    });

    REQUIRE(harness.ResetCommandList().ok);
    auto* list = harness.commandList();
    auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
      D3D12_RESOURCE_BARRIER barriers[2]{};
      barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[0].Transition = {keys.Get(), 0, before, after};
      barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[1].Transition = {values.Get(), 0, before, after};
      list->ResourceBarrier(2, barriers);
    };
    list->CopyBufferRegion(keys.Get(), 0, upload.Get(), 0, bytes);
    list->CopyBufferRegion(values.Get(), 0, upload.Get(), bytes, bytes);
    transition(dest, uav);

    const OneSweepDispatch dispatch{
        list,
        keys.Get(), keys->GetGPUVirtualAddress(),
        keyTemp.Get(), keyTemp->GetGPUVirtualAddress(),
        values.Get(), values->GetGPUVirtualAddress(),
        valueTemp.Get(), valueTemp->GetGPUVirtualAddress(),
        pass.Get(), pass->GetGPUVirtualAddress(),
        global.Get(), global->GetGPUVirtualAddress(),
        index.Get(), index->GetGPUVirtualAddress(),
        count,
    };
    OneSweepResult result{};
    REQUIRE(sort.Dispatch(dispatch, result).ok);
    REQUIRE(result.passCount == 4u);
    REQUIRE(result.sortedInPrimary);
    transition(uav, source);
    list->CopyBufferRegion(readback.Get(), 0, keys.Get(), 0, bytes);
    list->CopyBufferRegion(readback.Get(), bytes, values.Get(), 0, bytes);
    REQUIRE(harness.ExecuteAndWait().ok);
    REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    const auto* output = static_cast<const uint32_t*>(mapped);
    for (uint32_t i = 0; i < count; ++i) {
      if (output[i] != expected[i].first || output[count + i] != expected[i].second) {
        CAPTURE(i);
        CHECK(output[i] == expected[i].first);
        CHECK(output[count + i] == expected[i].second);
        break;
      }
    }
    readback->Unmap(0, nullptr);
  };

  uint32_t tested = 0;
  for (const uint32_t partition : {1792u, 2560u, 3584u, 7680u}) {
    for (const bool native16 : {false, true}) {
      CAPTURE(partition);
      CAPTURE(native16);
      const OneSweepVariant variant{partition, native16};
      const Status support = info.CheckVariantSupport(variant);
      if (!support.ok) {
        MESSAGE("Skipping OneSweep ", partition, native16 ? " Native16" : " standard", ": ", support.message);
        continue;
      }

      OneSweep sort;
      const Status status = sort.Initialize(harness.device(), &variant);
      REQUIRE_MESSAGE(status.ok, status.message);
      REQUIRE(sort.PartitionSize() == partition);
      for (const uint32_t count : {partition - 1, partition, partition + 1, 65539u}) {
        checkSort(sort, count);
      }
      ++tested;
    }
  }
  if (!info.IsSoftware()) {
    CHECK(tested > 0u);
  }
}

TEST_CASE("Renderer publishes attempted and committed counts before the prepare hook and custom sort") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  SortCountProbe probe;
  probe.Initialize(harness.device());
  RenderHooks hooks{};
  hooks.afterPrepare = [&](const RenderHookContext& context) { probe.Capture(context); };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;
  options.sortBackend = &probe;

  auto checkCounts = [](const SortCounts& counts, uint32_t attempted, uint32_t committed) {
    CHECK(counts.attempted == attempted);
    CHECK(counts.committed == committed);
    CHECK(counts.pairCount == committed);
    CHECK(counts.visibleCount == committed);
    CHECK(counts.sortCount == std::max(committed, 1u));
  };

  constexpr uint32_t capacity = renderer_internal::kMinSortPairCapacity;
  struct SceneCounts {
    uint32_t total;
    uint32_t visible;
  };
  const SceneCounts cases[] = {{capacity, capacity}, {capacity, capacity - 1u}, {257u, 257u}, {capacity, 0u},
                               {capacity, 1u}, {capacity, 2u}, {0u, 0u}};
  for (const auto& [total, visible] : cases) {
    CAPTURE(total);
    CAPTURE(visible);
    Scene scene{};
    GaussianSet set{};
    for (uint32_t i = 0; i < total; ++i) {
      Gaussian gaussian = MakeGaussian({i % 2u == 0u ? -0.2f : 0.2f, 0.0f, 2.5f}, 1.0f, 0.2f, 0.2f);
      if (i >= visible) {
        gaussian.opacity = -20.0f;
      }
      set.gaussians.push_back(gaussian);
    }
    if (total > 0u) {
      scene.splatSets.push_back(std::move(set));
    }
    UploadedSceneHandle sceneHandle{};
    REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);

    for (bool histograms : {false, true}) {
      CAPTURE(histograms);
      const RenderFrameContext frameContext = harness.FrameContext();
      RenderInput input = MakeRenderInput(64, 64);
      input.frameIndex = frameContext.frameIndex;
      input.settings.collectProjectionHistograms = histograms;
      REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
      OffscreenFrame frame{};
      REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
      REQUIRE(harness.ResetCommandList().ok);
      RenderResult result{};
      REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result).ok);
      harness.QueueColorReadback(frame);
      REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
      REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
      const SortCountSamples samples = probe.Readback();
      checkCounts(samples.afterPrepare, visible, visible);
      const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
      REQUIRE_FALSE(pixels.empty());
      CHECK((CountNonZeroPixels(pixels) > 0u) == (visible > 0u));
      if (histograms) {
        CHECK(result.stats.gaussiansVisible == visible);
      }
      if (total == 0u) {
        CHECK(result.resources.visibleSplatCount == 0u);
        CHECK(result.resources.drawInstanceCount == 0u);
        continue;
      }
      CHECK(result.stats.sortBackend == SortBackend::Custom);
      CHECK(probe.capacity == capacity);
      checkCounts(samples.beforeSort, visible, visible);
      checkCounts(samples.overflow, visible, std::min(visible, capacity - 1u));
      checkCounts(samples.zeroCapacity, visible, 0u);
      CHECK(samples.zeroCapacity.keys[0] == 0xFFFFFFFFu);
      CHECK(samples.zeroCapacity.values[0] == 0u);
    }
    REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
  }
}

TEST_CASE("Projection clips a sparse wave reservation at the sort capacity") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  SortCountProbe probe;
  probe.Initialize(harness.device());
  for (uint32_t limit = 0u; limit <= 4u; ++limit) {
    CAPTURE(limit);
    REQUIRE(harness.ResetCommandList().ok);
    probe.TestCapacity(harness.commandList(), limit);
    REQUIRE(harness.ExecuteAndWait().ok);
    REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
    const SortCountSamples samples = probe.Readback();
    CHECK(samples.afterPrepare.attempted == 3u);
    CHECK(samples.beforeSort.committed == std::min(limit, 3u));
    for (uint32_t i = 0u; i < 4u; ++i) {
      CAPTURE(i);
      const bool written = (i == 1u || i == 2u) && i < limit;
      const uint32_t lane = i == 1u ? 1u : 3u;
      CHECK(samples.afterPrepare.keys[i] == (written ? EncodeDepthSortKeyBackToFront(static_cast<float>(lane)) : 0xFFFFFFFFu));
      CHECK(samples.afterPrepare.values[i] == (written ? lane : 0xFFFFFFFFu));
    }
  }
}

TEST_CASE("Renderer blends overlapping equal-depth splats in their compacted order") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  SortCountProbe probe;
  probe.Initialize(harness.device());
  RenderHooks hooks{};
  hooks.afterPrepare = [&](const RenderHookContext& context) { probe.Capture(context); };
  hooks.afterSort = hooks.afterPrepare;
  AdvancedRenderOptions options{};
  options.hooks = &hooks;

  // Leave gaps in the first wave and only three splats in the last group.
  constexpr std::array<uint32_t, 4> indices = {1u, 3u, 255u, 258u};
  constexpr std::array<Vec3, 4> colors = {{{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f},
                                          {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f}}};
  Gaussian hidden = MakeGaussian({0.2f, 0.0f, 2.5f}, 0.0f, 0.0f, 0.0f);
  hidden.opacity = -20.0f;
  GaussianSet set{};
  set.gaussians.assign(259u, hidden);
  for (size_t i = 0; i < indices.size(); ++i) {
    Gaussian& gaussian = set.gaussians[indices[i]];
    gaussian = MakeGaussian({0.0f, 0.0f, 2.5f}, colors[i].x, colors[i].y, colors[i].z);
    gaussian.opacity = 0.0f;
  }
  Scene scene{};
  scene.splatSets.push_back(std::move(set));
  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);

  for (bool histograms : {false, true, false, true}) {
    CAPTURE(histograms);
    const RenderFrameContext frameContext = harness.FrameContext();
    RenderInput input = MakeRenderInput(65, 65);
    input.frameIndex = frameContext.frameIndex;
    input.settings.collectProjectionHistograms = histograms;
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(65, 65, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    RenderResult result{};
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result).ok);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
    REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

    const SortCountSamples samples = probe.Readback();
    REQUIRE(samples.afterPrepare.attempted == indices.size());
    REQUIRE(samples.afterPrepare.committed == indices.size());
    auto visible = samples.afterPrepare.indices;
    std::sort(visible.begin(), visible.end());
    REQUIRE(visible == indices);
    REQUIRE(samples.afterSort.committed == indices.size());
    CHECK(samples.afterSort.indices == samples.afterPrepare.indices);

    // Waves can reserve in any order. Each splat has alpha 0.5 at the center pixel.
    Vec3 expected{};
    for (uint32_t index : samples.afterPrepare.indices) {
      const auto it = std::find(indices.begin(), indices.end(), index);
      expected = (expected + colors[static_cast<size_t>(it - indices.begin())]) * 0.5f;
    }
    const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
    REQUIRE(pixels.size() == 65u * 65u * 4u);
    constexpr size_t center = (32u * 65u + 32u) * 4u;
    CHECK(std::abs(pixels[center] - expected.x * 255.0f) <= 2.0f);
    CHECK(std::abs(pixels[center + 1] - expected.y * 255.0f) <= 2.0f);
    CHECK(std::abs(pixels[center + 2] - expected.z * 255.0f) <= 2.0f);
  }
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Prepare, color and depth agree at the projected size and opacity cutoffs") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  SortCountProbe probe;
  probe.Initialize(harness.device());
  RenderHooks hooks{};
  hooks.afterPrepare = [&](const RenderHookContext& context) { probe.Capture(context); };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;

  // Center both splats on pixels. Antialiasing widens the smaller splat and drops the
  // opacity of the larger one below 1/255.
  RenderInput input = MakeRenderInput(65, 65);
  input.settings.outputDepth = true;
  const float x = 12.0f * 2.5f / (32.5f * input.proj.m[0]);
  Gaussian tiny = MakeGaussian({-x, 0.0f, 2.5f}, 1.0f, 0.0f, 0.0f);
  tiny.scale = {0.0055f, 0.0055f, 0.0055f};
  tiny.opacity = 4.0f;
  Gaussian faint = MakeGaussian({x, 0.0f, 2.5f}, 0.0f, 1.0f, 0.0f);
  faint.scale = {0.008f, 0.008f, 0.008f};
  faint.opacity = -4.0f;
  GaussianSet set{};
  set.gaussians = {tiny, faint};
  Scene scene{};
  scene.splatSets.push_back(std::move(set));
  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);

  const Vec4 clip = Mul(input.proj, Vec4{0.0f, 0.0f, 2.5f, 1.0f});
  constexpr size_t left = 32u * 65u + 20u;
  constexpr size_t right = 32u * 65u + 44u;
  for (bool antialiasing : {false, true}) {
    for (bool histograms : {false, true}) {
      CAPTURE(antialiasing);
      CAPTURE(histograms);
      const RenderFrameContext frameContext = harness.FrameContext();
      input.frameIndex = frameContext.frameIndex;
      input.settings.antialiasing = antialiasing;
      input.settings.collectProjectionHistograms = histograms;
      REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
      OffscreenFrame frame{};
      REQUIRE(harness.CreateOffscreenFrame(65, 65, frame, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
      REQUIRE(harness.ResetCommandList().ok);
      RenderResult result{};
      REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result).ok);
      harness.QueueColorReadback(frame);
      harness.QueueReadback(harness.commandList(), frame.depth);
      REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
      REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

      const SortCounts counts = probe.Readback().afterPrepare;
      CHECK(counts.attempted == 1u);
      REQUIRE(counts.committed == 1u);
      CHECK(counts.indices[0] == (antialiasing ? 0u : 1u));
      const auto color = harness.ReadbackColor(frame);
      const auto depth = harness.ReadbackPixels<float>(frame.depth);
      REQUIRE(color.size() == 65u * 65u * 4u);
      REQUIRE(depth.size() == 65u * 65u);
      CHECK((color[left * 4u] > 0u) == antialiasing);
      CHECK((color[right * 4u + 1u] > 0u) == !antialiasing);
      CHECK(depth[antialiasing ? left : right] == doctest::Approx(clip.z / clip.w));
      CHECK(depth[antialiasing ? right : left] == 1.0f);
    }
  }
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Faint splats keep their color falloff and depth coverage in offset viewports") {
  RenderHarness harness;
  RendererConfig config{};
  config.cullScreenRadius = 0.0f;
  config.projectionBufferBudgetBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  REQUIRE(harness.Initialize(config).ok);

  D3D12_QUERY_HEAP_DESC queryDesc{};
  queryDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
  queryDesc.Count = 1;
  ComPtr<ID3D12QueryHeap> queries;
  REQUIRE(SUCCEEDED(harness.device()->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(queries.GetAddressOf()))));
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> readback;
  REQUIRE(SUCCEEDED(harness.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                              nullptr, IID_PPV_ARGS(readback.GetAddressOf()))));

  // At z = 2, one world unit spans 32 pixels. Use byte opacity to hit 1/255 exactly.
  RenderInput input = MakeRenderInput(65, 65);
  input.proj.m[0] = input.proj.m[5] = 64.0f / 32.5f;
  input.settings.gaussianScalingModifier = 1.0f;
  input.settings.maxAxisPixels = 16.0f;
  input.settings.outputDepth = true;
  const Vec4 clip = Mul(input.proj, Vec4{0.0f, 0.0f, 2.0f, 1.0f});
  auto check = [&](float sigmaX, float sigmaY, float opacity, float variance, float left, float top) {
    CAPTURE(sigmaX);
    CAPTURE(sigmaY);
    CAPTURE(opacity);
    CAPTURE(variance);
    CAPTURE(left);
    CAPTURE(top);
    Gaussian gaussian = MakeGaussian({0.0f, 0.0f, 2.0f}, 1.25f, 0.0f, 0.0f);
    gaussian.scale = {sigmaX / 32.0f, sigmaY / 32.0f, 0.125f};
    gaussian.opacity = std::log(opacity / (255.0f - opacity));
    Scene scene{};
    scene.vramFormat.rgbaFormat = VramAttributeFormat::Uint8;
    scene.splatSets.resize(1);
    scene.splatSets[0].gaussians.push_back(gaussian);
    UploadedSceneHandle handle{};
    REQUIRE(harness.renderer().CreateUploadedScene(scene, handle).ok);

    const float sx = std::sqrt(sigmaX * sigmaX + variance);
    const float sy = std::sqrt(sigmaY * sigmaY + variance);
    const float peak = opacity * sigmaX * sigmaY / (sx * sy);
    const float axisX = std::clamp(std::sqrt(8.0f) * sx, 0.5f, input.settings.maxAxisPixels);
    const float axisY = std::clamp(std::sqrt(8.0f) * sy, 0.5f, input.settings.maxAxisPixels);
    std::array<uint64_t, 2> invocations{};
    for (auto degree : {ShadingDegree::Dc, ShadingDegree::Degree3}) {
      CAPTURE(degree);
      const auto context = harness.FrameContext();
      input.frameIndex = context.frameIndex;
      input.settings.shadingDegree = degree;
      input.settings.antialiasing = variance > 0.0f;
      input.settings.antialiasingStrength = variance / 0.3f;
      REQUIRE(harness.renderer().PrepareSceneForRender(handle, input, context).ok);
      OffscreenFrame frame{};
      REQUIRE(harness.CreateOffscreenFrame(96, 96, frame, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
      frame.binding.viewport = {left, top, 65.0f, 65.0f, 0.0f, 1.0f};
      REQUIRE(harness.ResetCommandList().ok);
      auto* list = harness.commandList();
      list->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
      RenderResult result{};
      REQUIRE(harness.renderer().Render(list, frame.binding, handle, input, context, result).ok);
      list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
      list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, readback.Get(), 0);
      harness.QueueColorReadback(frame);
      harness.QueueReadback(list, frame.depth);
      REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
      CHECK(result.stats.projectionBufferBytes == (degree == ShadingDegree::Dc ? 0u : config.projectionBufferBudgetBytes));
      void* mapped = nullptr;
      REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
      const auto stats = *static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(mapped);
      readback->Unmap(0, nullptr);
      CHECK(stats.IAPrimitives == 4u);
      invocations[degree == ShadingDegree::Dc ? 0 : 1] = stats.PSInvocations;

      const auto color = harness.ReadbackColor(frame);
      const auto depth = harness.ReadbackPixels<float>(frame.depth);
      REQUIRE(color.size() == 96u * 96u * 4u);
      REQUIRE(depth.size() == 96u * 96u);
      size_t colorErrors = 0;
      size_t depthErrors = 0;
      for (size_t i = 0; i < depth.size(); ++i) {
        const float x = (static_cast<float>(i % 96) - left - 32.0f) / axisX;
        const float y = (static_cast<float>(i / 96) - top - 32.0f) / axisY;
        const float r2 = x * x + y * y;
        const float alpha = peak * std::exp(-4.0f * r2);
        const bool covered = r2 <= 1.0f && alpha >= 1.0f;
        const uint8_t red = color[i * 4u];
        if ((red != 0u) != covered || (covered && std::abs(red - alpha) > 1.0f)) {
          ++colorErrors;
        }
        if (depth[i] != doctest::Approx(covered ? clip.z / clip.w : 1.0f)) {
          ++depthErrors;
        }
      }
      CHECK(colorErrors == 0u);
      CHECK(depthErrors == 0u);
    }
    REQUIRE(harness.renderer().DestroyUploadedScene(handle).ok);
    return invocations;
  };

  // The center survives at the cutoff. A quarter-pixel splat can cover just one sample or none.
  check(0.25f, 0.25f, 1.0f, 0.0f, 11.0f, 7.0f);
  check(1.0f, 1.0f, 1.0f, 0.0f, 11.0f, 7.0f);
  check(0.25f, 0.25f, 2.0f, 0.0f, 11.25f, 7.0f);
  check(0.25f, 0.25f, 2.0f, 0.0f, 11.3125f, 7.0f);
  check(0.5f, 0.125f, 4.0f, 0.0f, 11.0f, 7.25f);
  check(0.5f, 0.5f, 4.0f, 0.3f, 11.25f, 7.5f);
  check(8.0f, 4.0f, 16.0f, 0.0f, 0.0f, 0.0f);
  check(8.0f, 4.0f, 16.0f, 0.3f, 11.25f, 7.5f);
  check(8.0f, 4.0f, 240.0f, 0.0f, 11.25f, 7.5f);

  // Both splats have the same filtered axes. Antialiasing drops the peak
  // opacity of the second splat from 128/255 to 2/255.
  const auto full = check(8.0f, 8.0f, 128.0f, 0.0f, 11.25f, 7.5f);
  const auto faint = check(1.0f, 1.0f, 128.0f, 63.0f, 11.25f, 7.5f);
  for (size_t i = 0; i < full.size(); ++i) {
    CHECK(faint[i] > 0u);
    CHECK(faint[i] < full[i]);
  }
  REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
}

TEST_CASE("Renderer toggles projection histograms while preserving pixels, visible counts and GPU timing") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  Scene scene = MakeTinyScene();
  scene.splatSets.front().gaussians[0].opacity = -1.0f;
  scene.splatSets.front().gaussians[1].opacity = 8.0f;
  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);

  RenderInput input = MakeRenderInput(64, 64);
  RenderResult result{};
  RenderHooks hooks{};
  hooks.beforePrepare = [](const RenderHookContext& context) {
    CHECK_FALSE(context.resources->projectionActiveThreads.IsValid());
    CHECK(context.resources->visibleCounter.sizeBytes == 2u * sizeof(uint32_t));
  };
  hooks.afterPrepare = [](const RenderHookContext& context) {
    CHECK(context.resources->projectionActiveThreads.IsValid() == context.input->settings.collectProjectionHistograms);
  };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;
  std::vector<uint8_t> reference;
  bool previousEnabled = false;
  for (bool enabled : {false, false, true, true, true, false, false, true, true}) {
    const RenderFrameContext frameContext = harness.FrameContext();
    CAPTURE(frameContext.frameIndex);
    input.frameIndex = frameContext.frameIndex;
    input.settings.collectProjectionHistograms = enabled;
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result).ok);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);

    const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
    if (reference.empty()) {
      REQUIRE(CountNonZeroPixels(pixels) > 0u);
      reference = pixels;
    } else {
      CHECK(pixels == reference);
      CHECK(result.stats.gaussiansVisible == 2u);
      CHECK(result.stats.gpuMs > 0.0f);
    }
    CHECK(result.resources.projectionActiveThreads.IsValid() == enabled);
    CHECK(result.resources.visibleCounter.state ==
          (enabled ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    if (!enabled) {
      CHECK(result.resources.visibleCounter.sizeBytes == 2u * sizeof(uint32_t));
    }

    HistogramData alpha{};
    HistogramData threads{};
    if (enabled && previousEnabled) {
      // Both splats project in the same subgroup with sigmoid opacities near 0.27 and 1.
      alpha.bins[13] = 1.0f;
      alpha.bins[49] = 1.0f;
      threads.bins[1] = 1.0f;
    }
    CHECK(result.stats.splatAlpha.bins == alpha.bins);
    CHECK(result.stats.projectionActiveThreads.bins == threads.bins);
    previousEnabled = enabled;
  }
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer drops pending projection histograms when a queued frame disables collection") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);

  // Record both frames before submitting either so they use separate residency instances.
  std::array<OffscreenFrame, 2> frames{};
  std::array<ComPtr<ID3D12CommandAllocator>, 2> allocators{};
  std::array<ComPtr<ID3D12GraphicsCommandList>, 2> commandLists{};
  std::array<RenderResult, 2> results{};
  RenderInput input = MakeRenderInput(64, 64);
  const uint64_t firstFenceValue = harness.FrameContext().submissionFenceValue;
  for (size_t i = 0; i < frames.size(); ++i) {
    RenderFrameContext frameContext = harness.FrameContext();
    frameContext.frameIndex = i;
    frameContext.submissionFenceValue = firstFenceValue + i;
    input.frameIndex = i;
    input.settings.collectProjectionHistograms = i == 0;
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
    REQUIRE(harness.CreateOffscreenFrame(64, 64, frames[i]).ok);
    REQUIRE(harness.CreateCommandList(allocators[i], commandLists[i]).ok);
    REQUIRE(harness.renderer().Render(commandLists[i].Get(), frames[i].binding, sceneHandle, input, frameContext, results[i]).ok);
  }
  for (size_t i = 0; i < frames.size(); ++i) {
    REQUIRE(harness.ExecuteCommandList(commandLists[i].Get(), results[i].submission.uploadSyncPoint, firstFenceValue + i).ok);
  }
  REQUIRE(harness.WaitForSubmittedWork().ok);

  const RenderFrameContext frameContext = harness.FrameContext();
  input.frameIndex = frameContext.frameIndex;
  input.settings.collectProjectionHistograms = true;
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext).ok);
  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);
  RenderResult result{};
  REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, result).ok);
  REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
  CHECK(result.stats.gaussiansVisible == 2u);
  CHECK(result.stats.gpuMs > 0.0f);
  CHECK(result.stats.splatAlpha.bins == HistogramData{}.bins);
  CHECK(result.stats.projectionActiveThreads.bins == HistogramData{}.bins);
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer applies the screen radius threshold to coincident splats") {
  RendererConfig config{};
  config.cullScreenRadius = 8.0f;
  RenderHarness harness;
  const Status init = harness.Initialize(config);
  REQUIRE_MESSAGE(init.ok, init.message);

  Scene scene{};
  GaussianSet set{};
  set.scalingModifier = 2.0f;
  set.gaussians.push_back(MakeGaussian({0.0f, 0.0f, 10.0f}, 1.0f, 0.0f, 0.0f));
  set.gaussians.front().scale = {0.001f, 0.001f, 0.001f};
  set.gaussians.push_back(MakeGaussian({0.0f, 0.0f, 10.0f}, 0.0f, 1.0f, 0.0f));
  scene.splatSets.push_back(std::move(set));

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);
  RenderInput input = MakeRenderInput(64, 64);
  input.settings.gaussianScalingModifier = 1.0f;
  RenderPreparationResult preparation{};
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, harness.FrameContext(), &preparation).ok);
  CHECK(preparation.stats.residentGaussians == 0u);
  CHECK(preparation.stats.streamedUploads == 0u);

  input.settings.gaussianScalingModifier = 2.0f;
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, harness.FrameContext(), &preparation).ok);
  CHECK(preparation.stats.residentGaussians == 2u);
  CHECK(preparation.stats.streamedUploads == 1u);
}

TEST_CASE("Renderer prepares negative view-space Z residency") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderInput input = MakeRenderInput(64, 64);
  input.view = LookAt({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f}, {0.0f, 1.0f, 0.0f});
  input.settings.positiveViewSpaceZ = false;
  RenderPreparationResult preparation{};
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, harness.FrameContext(), &preparation).ok);
  CHECK(preparation.stats.residentGaussians == 2u);
  CHECK(preparation.stats.residentChunks == 1u);
}

TEST_CASE("Renderer preserves projected covariance with negative view-space Z") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeAnisotropicScene(), sceneHandle).ok);

  auto render = [&](bool positiveViewSpaceZ) {
    RenderInput input = MakeRenderInput(96, 96);
    input.settings.positiveViewSpaceZ = positiveViewSpaceZ;
    if (!positiveViewSpaceZ) {
      input.view.m[10] = -input.view.m[10];
      input.proj.m[10] = -input.proj.m[10];
      input.proj.m[14] = -input.proj.m[14];
    }

    RenderPreparationResult preparation{};
    RenderResult renderResult{};
    const RenderFrameContext frameContext = harness.FrameContext();
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(96, 96, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
    return harness.ReadbackColor(frame);
  };

  const std::vector<uint8_t> positiveZ = render(true);
  const std::vector<uint8_t> negativeZ = render(false);
  REQUIRE_FALSE(positiveZ.empty());
  REQUIRE_FALSE(negativeZ.empty());
  CHECK(negativeZ == positiveZ);

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer reports dirty render errors as requiring submission") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderPreparationResult preparation{};
  const RenderInput input = MakeRenderInput(64, 64);
  RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);

  RenderHooks hooks{};
  hooks.beforePrepare = [](const RenderHookContext&) { throw std::runtime_error("forced render hook failure"); };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;
  RenderResult result{};
  const Status rendered = harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result);
  CHECK_FALSE(rendered.ok);
  CHECK(result.submission.submissionRequired);
  CHECK(result.submission.submissionRequired);
  REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
  CHECK(harness.renderer().Reset().ok);
}

TEST_CASE("Renderer GPU resource snapshot does not publish a direct fence lease") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderPreparationResult preparation{};
  const RenderInput input = MakeRenderInput(64, 64);
  RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  UploadedSceneGpuResources resources{};
  RenderFrameContext stale = frameContext;
  stale.completedFenceValue = stale.submissionFenceValue;
  CHECK_FALSE(harness.renderer().GetUploadedSceneGpuResources(sceneHandle, stale, resources).ok);
  CHECK_FALSE(harness.renderer().AcquireUploadedSceneGpuResources(sceneHandle, stale, resources).ok);

  resources = {};
  REQUIRE(harness.renderer().GetUploadedSceneGpuResources(sceneHandle, frameContext, resources).ok);
  CHECK(resources.scene == sceneHandle);
  CHECK(resources.leaseFence == nullptr);
  CHECK(resources.leaseFenceValue == 0);
  CHECK_FALSE(resources.submission.submissionRequired);
  CHECK(resources.sceneGaussians.IsValid());
  CHECK(resources.sceneIndexToChunk.IsValid());
  CHECK_FALSE(resources.sceneGaussians.callerMayTransition);
  CHECK_FALSE(resources.sceneIndexToChunk.callerMayTransition);
  CHECK_FALSE(resources.sortedSceneIndices.IsValid());
  CHECK_FALSE(resources.visibleCounter.IsValid());
  REQUIRE(resources.chunks.size() == 1u);
  CHECK(resources.chunks.front().gaussianData.IsValid());
  CHECK_FALSE(resources.chunks.front().gaussianData.callerMayTransition);
  CHECK(harness.renderer().Reset().ok);
}

TEST_CASE("Renderer GPU resource lease holds destruction until the caller fence is signaled") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderPreparationResult preparation{};
  const RenderInput input = MakeRenderInput(64, 64);
  const RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  UploadedSceneGpuResources resources{};
  REQUIRE(harness.renderer().AcquireUploadedSceneGpuResources(sceneHandle, frameContext, resources).ok);
  CHECK(resources.scene == sceneHandle);
  CHECK(resources.leaseFence == frameContext.fence);
  CHECK(resources.leaseFenceValue == frameContext.submissionFenceValue);
  CHECK(resources.submission.submissionRequired);
  CHECK(resources.sceneGaussians.IsValid());
  CHECK(resources.sceneGaussians.lifetime == GpuViewLifetime::UploadedSceneLifetime);
  CHECK(resources.sceneGaussians.access == GpuResourceAccess::ReadOnly);
  CHECK_FALSE(resources.sceneGaussians.callerMayTransition);
  CHECK_FALSE(resources.sceneGaussians.callerMayWrite);
  REQUIRE(resources.chunks.size() == 1u);
  CHECK(resources.chunks.front().gaussianData.IsValid());
  CHECK(resources.chunks.front().gaussianData.lifetime == GpuViewLifetime::UploadedSceneLifetime);
  CHECK(resources.chunks.front().gaussianData.access == GpuResourceAccess::ReadOnly);
  CHECK_FALSE(resources.chunks.front().gaussianData.callerMayTransition);
  CHECK_FALSE(resources.chunks.front().gaussianData.callerMayWrite);
  auto destroyFuture = std::async(std::launch::async, [&]() {
    return harness.renderer().DestroyUploadedScene(sceneHandle);
  });
  CHECK(destroyFuture.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout);
  REQUIRE(harness.SignalFenceOnly().ok);
  REQUIRE(destroyFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(destroyFuture.get().ok);
}

TEST_CASE("Renderer reset refuses outstanding mutation tokens and recovers after end") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  SceneMutationToken token{};
  REQUIRE(harness.renderer().BeginSceneMutation(sceneHandle, token).ok);
  SceneAccessInfo accessInfo{};
  REQUIRE(harness.renderer().GetSceneAccessInfo(sceneHandle, accessInfo).ok);
  CHECK(accessInfo.mutationActive);
  CHECK_FALSE(harness.renderer().Reset().ok);
  REQUIRE(harness.renderer().EndSceneMutation(token).ok);
  CHECK(harness.renderer().Reset().ok);
}

TEST_CASE("Renderer device loss wakes blocked scene access calls") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  SceneMutationToken token{};
  REQUIRE(harness.renderer().BeginSceneMutation(sceneHandle, token).ok);

  const RenderInput input = MakeRenderInput(64, 64);
  RenderFrameContext frameContext = harness.FrameContext();
  auto prepareFuture = std::async(std::launch::async, [&]() {
    RenderPreparationResult preparation{};
    return harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation);
  });

  SceneMutationToken blockedToken{};
  auto mutationFuture = std::async(std::launch::async, [&]() {
    return harness.renderer().BeginSceneMutation(sceneHandle, blockedToken);
  });

  CHECK(prepareFuture.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout);
  CHECK(mutationFuture.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout);

  harness.renderer().NotifyDeviceLost();

  REQUIRE(prepareFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  REQUIRE(mutationFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK_FALSE(prepareFuture.get().ok);
  CHECK_FALSE(mutationFuture.get().ok);
  CHECK_FALSE(harness.renderer().EndSceneMutation(token).ok);
}

TEST_CASE("Raster device-lost shutdown releases retained resources") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  GaussianRasterPipeline raster;
  RendererConfig config{};
  config.projectionBufferBudgetBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  Status rasterInit = raster.Initialize(harness.device(), harness.queue(), harness.fence(), nullptr, nullptr, config);
  REQUIRE_MESSAGE(rasterInit.ok, rasterInit.message);

  Scene scene = MakeTinyScene();
  std::vector<uint64_t> chunkIds{1u};
  REQUIRE(raster.CreateOrUpdateScene(1u, scene, chunkIds).ok);
  auto render = [&]() {
    const auto context = harness.FrameContext();
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    RenderResult result{};
    FrameStats stats{};
    uint64_t cutoff = 0;
    REQUIRE(raster.Render(harness.commandList(), frame.binding, 1, {}, MakeRenderInput(64, 64), stats, nullptr, &result,
                          &context, cutoff).ok);
    CHECK(stats.projectionBufferBytes == config.projectionBufferBudgetBytes);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
    return harness.ReadbackColor(frame);
  };
  const auto before = render();
  REQUIRE(CountNonZeroPixels(before) > 0u);
  raster.NotifyDeviceLost();
  CHECK_FALSE(raster.ShutdownDeviceLost().ok);
  config.projectionBufferBudgetBytes = 0;
  REQUIRE(raster.Initialize(harness.device(), harness.queue(), harness.fence(), nullptr, nullptr, config).ok);
  REQUIRE(raster.CreateOrUpdateScene(1u, scene, chunkIds).ok);
  CHECK(render() == before);
  CHECK(raster.Shutdown().ok);
}

TEST_CASE("Renderer uploads and exposes every VRAM format combination") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  const std::array<VramAttributeFormat, 3> formats{
      VramAttributeFormat::Float32,
      VramAttributeFormat::Float16,
      VramAttributeFormat::Uint8,
  };

  for (VramAttributeFormat rgbaFormat : formats) {
    for (VramAttributeFormat shFormat : formats) {
      Scene scene = MakeTinyScene();
      scene.vramFormat = {rgbaFormat, shFormat};
      UploadedSceneHandle sceneHandle{};
      REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);
      RenderPreparationResult preparation{};
      const RenderInput input = MakeRenderInput(48, 48);
      const RenderFrameContext frameContext = harness.FrameContext();
      REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
      UploadedSceneGpuResources resources{};
      REQUIRE(harness.renderer().GetUploadedSceneGpuResources(sceneHandle, frameContext, resources).ok);
      CHECK(resources.vramFormat.rgbaFormat == rgbaFormat);
      CHECK(resources.vramFormat.shFormat == shFormat);
      CHECK(resources.packedStrideBytes == EstimatePackedGaussianStrideBytes(scene.vramFormat));
      CHECK(resources.sceneGaussians.strideBytes == resources.packedStrideBytes);
      REQUIRE(harness.SignalFenceOnly().ok);
      REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
    }
  }
}

TEST_CASE("Renderer renders every VRAM format combination") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  const std::array<VramAttributeFormat, 3> formats{
      VramAttributeFormat::Float32,
      VramAttributeFormat::Float16,
      VramAttributeFormat::Uint8,
  };

  for (VramAttributeFormat rgbaFormat : formats) {
    for (VramAttributeFormat shFormat : formats) {
      Scene scene = MakeDirectionalShScene();
      scene.vramFormat = {rgbaFormat, shFormat};
      UploadedSceneHandle sceneHandle{};
      REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle).ok);
      RenderPreparationResult preparation{};
      RenderResult renderResult{};
      const RenderInput input = MakeRenderInput(64, 64);
      const RenderFrameContext frameContext = harness.FrameContext();
      REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
      OffscreenFrame frame{};
      REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
      REQUIRE(harness.ResetCommandList().ok);
      REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
      harness.QueueColorReadback(frame);
      REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
      const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
      REQUIRE_FALSE(pixels.empty());
      uint8_t peakColor = 0;
      for (size_t i = 0; i + 3u < pixels.size(); i += 4u) {
        peakColor = std::max({peakColor, pixels[i], pixels[i + 1u], pixels[i + 2u]});
      }
      CHECK(peakColor > 100u);
      CHECK(peakColor < 155u);
      REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
    }
  }
}

TEST_CASE("Projection reuse preserves color and depth across packed formats and shading degrees") {
  auto capture = [](uint64_t budget) {
    RenderHarness harness;
    RendererConfig config{};
    config.projectionBufferBudgetBytes = budget;
    REQUIRE(harness.Initialize(config).ok);

    std::vector<FramePixels> frames;
    const std::array formats{VramAttributeFormat::Float32, VramAttributeFormat::Float16, VramAttributeFormat::Uint8};
    for (auto rgba : formats) {
      for (auto sh : formats) {
        Scene scene = MakeAnisotropicScene();
        scene.vramFormat = {rgba, sh};
        for (auto& gaussian : scene.splatSets[0].gaussians) {
          for (size_t i = 0; i < 48; ++i) {
            if (i % 16 != 0) {
              gaussian.sh[i] = 0.01f * static_cast<float>(static_cast<int>(i % 13) - 6);
            }
          }
        }
        UploadedSceneHandle handle{};
        REQUIRE(harness.renderer().CreateUploadedScene(scene, handle).ok);
        for (auto degree : {ShadingDegree::Dc, ShadingDegree::Degree1, ShadingDegree::Degree2, ShadingDegree::Degree3}) {
          const auto context = harness.FrameContext();
          RenderInput input = MakeRenderInput(64, 64);
          input.frameIndex = context.frameIndex;
          input.settings.outputDepth = true;
          input.settings.shadingDegree = degree;
          input.settings.collectProjectionHistograms = degree == ShadingDegree::Degree2;
          REQUIRE(harness.renderer().PrepareSceneForRender(handle, input, context).ok);
          OffscreenFrame frame{};
          REQUIRE(harness.CreateOffscreenFrame(64, 64, frame, DXGI_FORMAT_R8G8B8A8_UNORM, true).ok);
          REQUIRE(harness.ResetCommandList().ok);
          RenderResult result{};
          REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, handle, input, context, result).ok);
          CHECK(result.stats.projectionBufferBytes == (degree == ShadingDegree::Dc ? 0u : budget));
          harness.QueueColorReadback(frame);
          harness.QueueReadback(harness.commandList(), frame.depth);
          REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
          frames.push_back({harness.ReadbackColor(frame), harness.ReadbackPixels<float>(frame.depth)});
        }
        REQUIRE(harness.renderer().DestroyUploadedScene(handle).ok);
      }
    }
    REQUIRE_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
    return frames;
  };

  const auto fallback = capture(0);
  const auto projected = capture(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
  REQUIRE(projected.size() == fallback.size());
  for (size_t i = 0; i < projected.size(); ++i) {
    CAPTURE(i);
    const auto& a = fallback[i];
    const auto& b = projected[i];
    REQUIRE(CountNonZeroPixels(a.color) > 0u);
    REQUIRE(a.depth.size() == 64u * 64u);
    // Compute and vertex shaders can round the same expression differently.
    CHECK(std::equal(a.color.begin(), a.color.end(), b.color.begin(), b.color.end(),
                     [](uint8_t x, uint8_t y) { return std::abs(x - y) <= 1; }));
    CHECK(std::equal(a.depth.begin(), a.depth.end(), b.depth.begin(), b.depth.end(),
                     [](float x, float y) { return (x == 1.0f) == (y == 1.0f) && std::abs(x - y) <= 2e-7f; }));
  }
}

TEST_CASE("Renderer final render path works") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);

  RenderPreparationResult preparation{};
  RenderResult renderResult{};
  RenderInput input = MakeRenderInput(96, 96);
  input.settings.maxAxisPixels = 512.0f;
  const RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(96, 96, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);
  REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
  harness.QueueColorReadback(frame);
  REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
  const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
  REQUIRE_FALSE(pixels.empty());
  CHECK(CountNonZeroPixels(pixels) > 0u);

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer writes color and depth on first use and reuse of the same target formats") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderInput input = MakeRenderInput(64, 64);
  input.settings.outputDepth = true;

  auto render = [&]() {
    const RenderFrameContext frameContext = harness.FrameContext();
    RenderPreparationResult preparation{};
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

    // The renderer creates the RGBA pipeline at initialization. Request a new color format and a depth target.
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(64, 64, frame, DXGI_FORMAT_B8G8R8A8_UNORM, true).ok);
    REQUIRE(harness.ResetCommandList().ok);
    RenderResult result{};
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, result).ok);
    harness.QueueColorReadback(frame);
    harness.QueueReadback(harness.commandList(), frame.depth);
    REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
    CHECK(result.resources.depthOutput == DepthOutputKind::ApproximateSplatDepth);
    auto color = harness.ReadbackColor(frame);
    auto depth = harness.ReadbackPixels<float>(frame.depth);
    REQUIRE(color.size() == 64u * 64u * 4u);
    REQUIRE(depth.size() == 64u * 64u);
    CHECK(CountNonZeroPixels(color) > 0u);
    CHECK(depth.front() == 1.0f);
    const Vec4 nearest = Mul(input.proj, Vec4{-0.2f, 0.0f, 2.5f, 1.0f});
    CHECK(depth[32u * 64u + 32u] == doctest::Approx(nearest.z / nearest.w));
    return std::make_pair(std::move(color), std::move(depth));
  };

  const auto [firstColor, firstDepth] = render();
  const auto [secondColor, secondDepth] = render();
  CHECK(firstColor == secondColor);
  CHECK(firstDepth == secondDepth);
  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer renders color alpha and depth modes") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);

  auto renderMode = [&](RenderType type) {
    RenderPreparationResult preparation{};
    RenderResult renderResult{};
    RenderInput input = MakeRenderInput(96, 96);
    input.settings.maxAxisPixels = 512.0f;
    input.settings.renderType = type;
    const RenderFrameContext frameContext = harness.FrameContext();
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(96, 96, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
    std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
    REQUIRE_FALSE(pixels.empty());
    CHECK(CountNonZeroPixels(pixels) > 0u);
    return pixels;
  };

  const std::vector<uint8_t> color = renderMode(RenderType::Color);
  const std::vector<uint8_t> alpha = renderMode(RenderType::Alpha);
  const std::vector<uint8_t> depth = renderMode(RenderType::Depth);

  CHECK(ImagesDiffer(color, alpha));
  CHECK(ImagesDiffer(color, depth));

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
}

TEST_CASE("Renderer survives repeated upload update render and reset cycles") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  std::vector<UploadedChunkHandle> chunks;
  REQUIRE(harness.renderer().CreateUploadedScene(MakeSceneWithColor(-0.15f, 1.0f, 0.1f, 0.1f), sceneHandle, &chunks).ok);
  REQUIRE(chunks.size() == 1u);

  for (uint32_t i = 0; i < 10u; ++i) {
    const float t = static_cast<float>(i) / 9.0f;
    Scene replacement = MakeSceneWithColor(-0.2f + t * 0.4f, 0.1f + t * 0.8f, 0.8f - t * 0.5f, 0.2f + t * 0.6f);
    REQUIRE(harness.renderer().UpdateUploadedChunk(sceneHandle, chunks.front(), replacement.splatSets.front()).ok);
    if ((i % 3u) == 1u) {
      UploadedChunkHandle extra{};
      REQUIRE(harness.renderer().AddUploadedChunk(sceneHandle, MakeSceneWithColor(0.25f, 0.1f, 0.5f, 1.0f).splatSets.front(), extra).ok);
      REQUIRE(harness.renderer().RemoveUploadedChunk(sceneHandle, extra).ok);
    }

    RenderPreparationResult preparation{};
    RenderResult renderResult{};
    const RenderInput input = MakeRenderInput(72, 72);
    const RenderFrameContext frameContext = harness.FrameContext();
    REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);
    OffscreenFrame frame{};
    REQUIRE(harness.CreateOffscreenFrame(72, 72, frame).ok);
    REQUIRE(harness.ResetCommandList().ok);
    REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
    harness.QueueColorReadback(frame);
    REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
    const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
    REQUIRE_FALSE(pixels.empty());
    CHECK(CountNonZeroPixels(pixels) > 0u);
  }

  REQUIRE(harness.renderer().DestroyUploadedScene(sceneHandle).ok);
  CHECK(harness.renderer().Reset().ok);
}

TEST_CASE("Renderer finalizes managed target state on dirty late render errors") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  REQUIRE(harness.renderer().CreateUploadedScene(MakeTinyScene(), sceneHandle).ok);
  RenderPreparationResult preparation{};
  const RenderInput input = MakeRenderInput(64, 64);
  const RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(64, 64, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);

  RenderHooks hooks{};
  hooks.afterRaster = [](const RenderHookContext&) { throw std::runtime_error("forced late render hook failure"); };
  AdvancedRenderOptions options{};
  options.hooks = &hooks;
  RenderResult result{};
  const Status rendered = harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, options, frameContext, result);
  CHECK_FALSE(rendered.ok);
  CHECK(result.submission.submissionRequired);
  harness.QueueColorReadback(frame);
  REQUIRE(harness.ExecuteAndWait(result.submission.uploadSyncPoint).ok);
  const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
  REQUIRE_FALSE(pixels.empty());
  CHECK_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());
}

TEST_CASE("Renderer initializes, uploads a tiny scene, and renders offscreen") {
  RenderHarness harness;
  const Status init = harness.Initialize();
  REQUIRE_MESSAGE(init.ok, init.message);

  UploadedSceneHandle sceneHandle{};
  std::vector<UploadedChunkHandle> chunkHandles;
  const Scene scene = MakeTinyScene();
  REQUIRE(harness.renderer().CreateUploadedScene(scene, sceneHandle, &chunkHandles).ok);
  REQUIRE(sceneHandle.IsValid());
  CHECK(chunkHandles.size() == 1u);

  RenderPreparationResult preparation{};
  RenderResult renderResult{};
  const RenderInput input = MakeRenderInput(128, 128);
  const RenderFrameContext frameContext = harness.FrameContext();
  REQUIRE(harness.renderer().PrepareSceneForRender(sceneHandle, input, frameContext, &preparation).ok);

  OffscreenFrame frame{};
  REQUIRE(harness.CreateOffscreenFrame(128, 128, frame).ok);
  REQUIRE(harness.ResetCommandList().ok);
  REQUIRE(harness.renderer().Render(harness.commandList(), frame.binding, sceneHandle, input, frameContext, renderResult).ok);
  harness.QueueColorReadback(frame);
  REQUIRE(harness.ExecuteAndWait(renderResult.submission.uploadSyncPoint).ok);
  CHECK_MESSAGE(harness.DeviceRemovedReason() == S_OK, harness.DebugMessages());

  const std::vector<uint8_t> pixels = harness.ReadbackColor(frame);
  REQUIRE_FALSE(pixels.empty());
  CHECK(CountNonZeroPixels(pixels) > 0u);
}

}  // namespace directxsplat
