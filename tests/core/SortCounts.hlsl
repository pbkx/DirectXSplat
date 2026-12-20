#include "../../directxsplat/src/shaders/gaussian_compute.hlsl"

RWByteAddressBuffer gSnapshot : register(u2);

[RootSignature("RootConstants(num32BitConstants=8, b0), UAV(u0), UAV(u1), UAV(u2), UAV(u3)")]
[numthreads(1, 1, 1)]
void CSCaptureSortCounts() {
  gSnapshot.Store2(0, gSortMetaVisibleCounter.Load2(0));
  gSnapshot.Store4(16, gSortMetaOut.Load4(0));
  gSnapshot.Store4(32, gSortMetaOut.Load4(16));
  gSnapshot.Store(48, 0u);
  gSnapshot.Store(64, 0xFFFFFFFFu);
  uint count = min(gSortMetaVisibleCounter.Load(4), 4u);
  for (uint i = 0u; i < count; ++i) {
    gSnapshot.Store(80u + 4u * i, gSortMetaValues[i]);
  }
}

[numthreads(256, 1, 1)]
void CSTestSortPairCapacity(uint3 tid : SV_GroupThreadID) {
  // Leave a guard on each side of a two-entry reservation.
  if (tid.x == 0u) {
    gVisibleCounter.Store(0, 1u);
  }
  if (tid.x < 4u) {
    gOutSortKeys[tid.x] = 0xFFFFFFFFu;
    gOutSortValues[tid.x] = 0xFFFFFFFFu;
  }
  DeviceMemoryBarrierWithGroupSync();

  // Only one wave has visible lanes, and its first lane is invisible.
  const uint lane = WaveGetLaneIndex();
  const bool active = WaveActiveAnyTrue(tid.x == 0u) && (lane == 1u || lane == 3u);
  WriteSortPair(active, lane, (float)lane, gSortCapacity);
}
