#include "gaussian_projection.hlsli"

StructuredBuffer<uint> gSortedSceneIndices : register(t1);
StructuredBuffer<ChunkPrepGpu> gChunkPrep : register(t2);
StructuredBuffer<uint> gSceneIndexToChunk : register(t3);
StructuredBuffer<RasterGaussian> gRasterGaussians : register(t4);

static const float kEdgePower = -4.0f;

float2 QuadCorner(uint vertexId, float alphaCutPower) {
  // Keep local coordinates in units of the full axes. Leave one subpixel
  // for vertex snapping even on the shortest axis (0.5 pixels).
  const float radius = min(1.0f, sqrt(saturate(alphaCutPower / kEdgePower)) + 1.0f / 128.0f);
  if (vertexId == 0u) return float2(-radius, -radius);
  if (vertexId == 1u) return float2(radius, -radius);
  if (vertexId == 2u) return float2(-radius, radius);
  return float2(radius, radius);
}

float GaussianPower(float2 positionXY, float2 centerPixel, float4 conicOpacity) {
  const float2 d = positionXY - centerPixel;
  return -0.5f * (conicOpacity.x * d.x * d.x + 2.0f * conicOpacity.y * d.x * d.y + conicOpacity.z * d.y * d.y);
}

bool LoadRasterGaussian(uint sceneIndex, bool reuseProjection, out RasterGaussian outG) {
  outG = (RasterGaussian)0;
  if (sceneIndex >= gSceneCount) {
    return false;
  }

  if (reuseProjection) {
    outG = gRasterGaussians[sceneIndex];
    return true;
  }

  uint chunkIndex = gSceneIndexToChunk[sceneIndex];
  if (chunkIndex >= gSetCount) {
    return false;
  }

  ChunkPrepGpu chunkPrep = gChunkPrep[chunkIndex];
  if (sceneIndex < chunkPrep.gaussianOffset || sceneIndex >= chunkPrep.gaussianOffset + chunkPrep.gaussianCount) {
    return false;
  }

  SetParamsGpu sp = chunkPrep.params;
  if (sp.visible == 0u) {
    return false;
  }

  ProjectedGaussian projection;
  if (!ProjectGaussian(sceneIndex, sp, projection)) {
    return false;
  }

  outG = MakeRasterGaussian(sceneIndex, projection);
  return true;
}

struct BeautyVSOut {
  float4 position : SV_Position;
  float2 local : TEXCOORD0;
  nointerpolation float4 colorOpacity : TEXCOORD1;
};

struct DepthVSOut {
  float4 position : SV_Position;
  float2 local : TEXCOORD0;
  nointerpolation float4 conicOpacity : TEXCOORD1;
  nointerpolation float2 centerPixel : TEXCOORD2;
  nointerpolation float ndcDepth : TEXCOORD3;
  nointerpolation float alphaCutPower : TEXCOORD4;
};

BeautyVSOut ExpandBeauty(uint vertexId, uint instanceId, bool reuseProjection) {
  BeautyVSOut o = (BeautyVSOut)0;
  const uint sceneIndex = gSortedSceneIndices[instanceId];
  RasterGaussian g;
  if (!LoadRasterGaussian(sceneIndex, reuseProjection, g)) {
    o.position = float4(0, 0, 0, 0);
    return o;
  }
  const float2 q = QuadCorner(vertexId, g.conicCutoff.w);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axes.xy * q.x + g.axes.zw * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.colorOpacity = g.colorOpacity;
  return o;
}

BeautyVSOut VSMainBeauty(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  return ExpandBeauty(vertexId, instanceId, false);
}

BeautyVSOut VSProjectedBeauty(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  return ExpandBeauty(vertexId, instanceId, true);
}

DepthVSOut ExpandDepth(uint vertexId, uint instanceId, bool reuseProjection) {
  DepthVSOut o = (DepthVSOut)0;
  const uint sceneIndex = gSortedSceneIndices[instanceId];
  RasterGaussian g;
  if (!LoadRasterGaussian(sceneIndex, reuseProjection, g)) {
    o.position = float4(0, 0, 0, 0);
    return o;
  }
  const float2 q = QuadCorner(vertexId, g.conicCutoff.w);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axes.xy * q.x + g.axes.zw * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.conicOpacity = float4(g.conicCutoff.xyz, g.colorOpacity.a);
  const float2 ndcXY = g.clipPos.xy / g.clipPos.w;
  o.centerPixel = gViewportOrigin + float2((ndcXY.x + 1.0) / gNdcX, (1.0 - ndcXY.y) / gNdcY);
  o.ndcDepth = saturate(g.clipPos.z / max(g.clipPos.w, 1e-6));
  o.alphaCutPower = g.conicCutoff.w;
  return o;
}

DepthVSOut VSMainDepth(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  return ExpandDepth(vertexId, instanceId, false);
}

DepthVSOut VSProjectedDepth(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  return ExpandDepth(vertexId, instanceId, true);
}

float4 PSMainBeauty(BeautyVSOut i) : SV_Target {
  const float r2 = dot(i.local, i.local);
  if (r2 > 1.0f) {
    discard;
  }

  // Test the final alpha. At exactly 1/255, interpolation can give the
  // center a slightly negative power even when the alpha is unchanged.
  const float alpha = min(0.99f, saturate(i.colorOpacity.a) * exp(kEdgePower * r2));
  if (alpha < kAlphaCut) {
    discard;
  }

  if (gRenderType == 1u) {
    return float4(1.0f, 1.0f, 1.0f, alpha);
  }
  if (gRenderType == 2u) {
    const float depth = 1.0f - saturate(i.colorOpacity.x / 10.0f);
    return float4(depth, depth, depth, alpha);
  }

  float3 color = i.colorOpacity.rgb;
  if (gGammaCorrection != 0u) {
    color = pow(saturate(color), 1.0f / 2.2f);
  }
  return float4(color, alpha);
}

float PSDepth(DepthVSOut i) : SV_Depth {
  const float r2 = dot(i.local, i.local);
  if (r2 > 1.0f) {
    discard;
  }
  const float power = GaussianPower(i.position.xy, i.centerPixel, i.conicOpacity);
  if (power > 0.0f || power < i.alphaCutPower) {
    discard;
  }
  return i.ndcDepth;
}
