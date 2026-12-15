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
}
