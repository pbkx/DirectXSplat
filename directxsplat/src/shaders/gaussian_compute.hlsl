#include "gaussian_projection.hlsli"

StructuredBuffer<ChunkPrepGpu> gChunkPrep : register(t1);
RWStructuredBuffer<uint> gOutSortKeys : register(u0);
RWStructuredBuffer<uint> gOutSortValues : register(u1);
RWByteAddressBuffer gVisibleCounter : register(u2);
RWStructuredBuffer<RasterGaussian> gOutRasterGaussians : register(u3);

static const uint kSplatAlphaHistogramBins = 50u;
static const uint kSplatAlphaHistogramOffset = 8u;
static const uint kProjectionThreadHistogramOffset = kSplatAlphaHistogramOffset + kSplatAlphaHistogramBins * 4u;
static const uint kProjectionThreadHistogramBins = 64u;
static const uint kProjectionSubgroupSize = 32u;
static const uint kProjectionSubgroupCount = 8u;

groupshared uint gPrepareSubgroupActiveThreads[8];

uint EncodeDepthKey(float depth) {
  uint bits = asuint(depth);
  uint mask = ((bits & 0x80000000u) != 0u) ? 0xFFFFFFFFu : 0x80000000u;
  uint sortableAscending = bits ^ mask;
  return ~sortableAscending;
}

bool WriteSortPair(bool active, uint idx, float viewDepth, uint capacity) {
  const uint count = WaveActiveCountBits(active);
  if (count == 0u) {
    return false;
  }

  // Count all visible lanes, even when the reservation crosses capacity.
  const uint offset = WavePrefixCountBits(active);
  uint base = 0u;
  if (WaveIsFirstLane()) {
    gVisibleCounter.InterlockedAdd(0, count, base);
  }
  const uint pairIndex = WaveReadLaneFirst(base) + offset;
  if (!active || pairIndex >= capacity) {
    return false;
  }

  gOutSortKeys[pairIndex] = EncodeDepthKey(viewDepth);
  gOutSortValues[pairIndex] = idx;
  return true;
}

void Prepare(uint3 groupId, uint3 groupThreadId, bool collectHistograms, bool writeProjection) {
  if (collectHistograms) {
    if (groupThreadId.x < kProjectionSubgroupCount) {
      gPrepareSubgroupActiveThreads[groupThreadId.x] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
  }

  bool active = false;
  uint idx = 0u;
  ProjectedGaussian projection = (ProjectedGaussian)0;
  uint chunkIndex = groupId.z * gChunkDispatchStride + groupId.y;
  if (chunkIndex < gSetCount) {
    ChunkPrepGpu chunkPrep = gChunkPrep[chunkIndex];
    SetParamsGpu sp = chunkPrep.params;
    uint localIndex = groupId.x * 256u + groupThreadId.x;
    if (sp.visible != 0u && localIndex < chunkPrep.gaussianCount) {
      idx = chunkPrep.gaussianOffset + localIndex;
      if (idx < gSceneCount) {
        active = ProjectGaussian(idx, sp, projection);
      }
    }
  }

  if (collectHistograms) {
    if (active) {
      uint ignored;
      uint alphaBin = min((uint)(saturate(projection.opacity) * (float)kSplatAlphaHistogramBins), kSplatAlphaHistogramBins - 1u);
      gVisibleCounter.InterlockedAdd(kSplatAlphaHistogramOffset + alphaBin * 4u, 1u, ignored);
      InterlockedAdd(gPrepareSubgroupActiveThreads[groupThreadId.x / kProjectionSubgroupSize], 1u, ignored);
    }
    GroupMemoryBarrierWithGroupSync();
    if (groupThreadId.x < kProjectionSubgroupCount) {
      uint count = gPrepareSubgroupActiveThreads[groupThreadId.x];
      if (count > 0u) {
        uint bin = min(count - 1u, kProjectionThreadHistogramBins - 1u);
        uint ignored;
        gVisibleCounter.InterlockedAdd(kProjectionThreadHistogramOffset + bin * 4u, 1u, ignored);
      }
    }
  }

  const bool emitted = WriteSortPair(active, idx, projection.viewDepth, gPairCapacity);
  if (writeProjection && emitted) {
    gOutRasterGaussians[idx] = MakeRasterGaussian(idx, projection);
  }
}

[numthreads(256, 1, 1)]
void CSPrepare(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
  Prepare(groupId, groupThreadId, false, false);
}

[numthreads(256, 1, 1)]
void CSPrepareWithHistograms(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
  Prepare(groupId, groupThreadId, true, false);
}

[numthreads(256, 1, 1)]
void CSPrepareRaster(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
  Prepare(groupId, groupThreadId, false, true);
}

[numthreads(256, 1, 1)]
void CSPrepareRasterWithHistograms(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
  Prepare(groupId, groupThreadId, true, true);
}

struct SortMetaGpu {
  uint pairCount;
  uint visibleCount;
  uint visibleBlocks;
  uint sortPassCount;
  uint sortCount;
  uint oneSweepPartitions;
  uint oneSweepGlobalHistPartitions;
  uint packDispatchCount;
};

cbuffer SortMetaConstants : register(b0) {
  uint gSortCapacity;
  uint gSortGroupSize;
  uint gSortPassCount;
  uint gOneSweepPartitionSize;
  uint gOneSweepGlobalHistPartitionSize;
  uint gIndirectCommandStride;
  uint gPackGroupSize;
  uint gSortPad;
};

RWStructuredBuffer<uint> gSortKeysFill : register(u0);
RWStructuredBuffer<uint> gSortValuesFill : register(u1);
RWByteAddressBuffer gSortVisibleCounter : register(u2);

[numthreads(256, 1, 1)]
void CSFillSortTail(uint3 tid : SV_DispatchThreadID) {
  uint index = tid.x;
  if (index >= gSortCapacity) {
    return;
  }
  uint visibleCount = min(gSortVisibleCounter.Load(0), gSortCapacity);
  if (index < visibleCount) {
    return;
  }
  gSortKeysFill[index] = 0xFFFFFFFFu;
  gSortValuesFill[index] = 0u;
}

RWByteAddressBuffer gSortMetaVisibleCounter : register(u0);
RWByteAddressBuffer gSortMetaOut : register(u1);
RWStructuredBuffer<uint> gSortMetaKeys : register(u2);
RWStructuredBuffer<uint> gSortMetaValues : register(u3);

[numthreads(1, 1, 1)]
void CSBuildSortMeta(uint3 tid : SV_DispatchThreadID) {
  // The waves fill consecutive entries up to capacity.
  uint attemptedCount = gSortMetaVisibleCounter.Load(0);
  uint pairCount = min(attemptedCount, gSortCapacity);
  gSortMetaVisibleCounter.Store(4, pairCount);
  uint sortCount = max(pairCount, 1u);
  uint visibleBlocks = (sortCount + (gSortGroupSize - 1u)) / max(gSortGroupSize, 1u);
  uint oneSweepPartitions = (sortCount + (max(gOneSweepPartitionSize, 1u) - 1u)) / max(gOneSweepPartitionSize, 1u);
  uint oneSweepGlobalHistPartitions = (sortCount + (max(gOneSweepGlobalHistPartitionSize, 1u) - 1u)) / max(gOneSweepGlobalHistPartitionSize, 1u);
  uint packDispatchCount = (sortCount + (max(gPackGroupSize, 1u) - 1u)) / max(gPackGroupSize, 1u);
  if (pairCount == 0u) {
    gSortMetaKeys[0] = 0xFFFFFFFFu;
    gSortMetaValues[0] = 0u;
  }
  gSortMetaOut.Store(0, pairCount);
  gSortMetaOut.Store(4, pairCount);
  gSortMetaOut.Store(8, visibleBlocks);
  gSortMetaOut.Store(12, gSortPassCount);
  gSortMetaOut.Store(16, sortCount);
  gSortMetaOut.Store(20, oneSweepPartitions);
  gSortMetaOut.Store(24, oneSweepGlobalHistPartitions);
  gSortMetaOut.Store(28, packDispatchCount);
}

RWByteAddressBuffer gDispatchArgsSortMeta : register(u0);
RWByteAddressBuffer gDispatchArgsOut : register(u1);

void StoreIndirectDispatchCommand(uint byteOffset, uint4 constants, uint3 dispatch) {
  gDispatchArgsOut.Store(byteOffset + 0u, constants.x);
  gDispatchArgsOut.Store(byteOffset + 4u, constants.y);
  gDispatchArgsOut.Store(byteOffset + 8u, constants.z);
  gDispatchArgsOut.Store(byteOffset + 12u, constants.w);
  gDispatchArgsOut.Store(byteOffset + 16u, dispatch.x);
  gDispatchArgsOut.Store(byteOffset + 20u, dispatch.y);
  gDispatchArgsOut.Store(byteOffset + 24u, dispatch.z);
}

[numthreads(1, 1, 1)]
void CSBuildOneSweepDispatchArgs(uint3 tid : SV_DispatchThreadID) {
  const uint pairCount = gDispatchArgsSortMeta.Load(16);
  const uint partitions = gDispatchArgsSortMeta.Load(20);
  const uint globalHistPartitions = gDispatchArgsSortMeta.Load(24);
  const uint stride = 28u;

  StoreIndirectDispatchCommand(stride * 0u, uint4(0u, 0u, partitions, 0u), uint3(256u, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 1u, uint4(pairCount, 0u, globalHistPartitions, 0u), uint3(globalHistPartitions, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 2u, uint4(0u, 0u, partitions, 0u), uint3(4u, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 3u, uint4(pairCount, 0u, partitions, 0u), uint3(partitions, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 4u, uint4(pairCount, 8u, partitions, 0u), uint3(partitions, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 5u, uint4(pairCount, 16u, partitions, 0u), uint3(partitions, 1u, 1u));
  StoreIndirectDispatchCommand(stride * 6u, uint4(pairCount, 24u, partitions, 0u), uint3(partitions, 1u, 1u));
}

RWByteAddressBuffer gFinalizeVisibleCounter : register(u0);
RWByteAddressBuffer gDrawArgs : register(u1);
RWByteAddressBuffer gFinalizeSortMeta : register(u2);

void ResetCounters() {
  gFinalizeVisibleCounter.Store(0, 0);
  gFinalizeVisibleCounter.Store(4, 0);
  gDrawArgs.Store(0, 0);
  gDrawArgs.Store(4, 0);
  gDrawArgs.Store(8, 0);
  gDrawArgs.Store(12, 0);
}

[numthreads(1, 1, 1)]
void CSReset(uint3 tid : SV_DispatchThreadID) {
  ResetCounters();
}

[numthreads(1, 1, 1)]
void CSResetWithHistograms(uint3 tid : SV_DispatchThreadID) {
  ResetCounters();
  [unroll]
  for (uint alphaBin = 0u; alphaBin < kSplatAlphaHistogramBins; ++alphaBin) {
    gFinalizeVisibleCounter.Store(kSplatAlphaHistogramOffset + alphaBin * 4u, 0);
  }
  [unroll]
  for (uint i = 0u; i < kProjectionThreadHistogramBins; ++i) {
    gFinalizeVisibleCounter.Store(kProjectionThreadHistogramOffset + i * 4u, 0);
  }
}

[numthreads(1, 1, 1)]
void CSFinalizeDrawArgs(uint3 tid : SV_DispatchThreadID) {
  uint pairCount = gFinalizeSortMeta.Load(0);
  gDrawArgs.Store(0, 4u);
  gDrawArgs.Store(4, pairCount);
  gDrawArgs.Store(8, 0u);
  gDrawArgs.Store(12, 0u);
}
