#include "gaussian_projection.hlsli"

StructuredBuffer<uint> gSortedSceneIndices : register(t1);
StructuredBuffer<ChunkPrepGpu> gChunkPrep : register(t2);
StructuredBuffer<uint> gSceneIndexToChunk : register(t3);
StructuredBuffer<RasterGaussian> gRasterGaussians : register(t4);

float2 QuadCorner(uint vertexId) {
  if (vertexId == 0u) return float2(-1.0f, -1.0f);
  if (vertexId == 1u) return float2(1.0f, -1.0f);
  if (vertexId == 2u) return float2(-1.0f, 1.0f);
  return float2(1.0f, 1.0f);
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
  nointerpolation float3 color : TEXCOORD1;
  nointerpolation float4 conicOpacity : TEXCOORD2;
  nointerpolation float alphaCutPower : TEXCOORD3;
  nointerpolation float ndcDepth : TEXCOORD4;
  nointerpolation float viewDistance : TEXCOORD5;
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
  const float2 q = QuadCorner(vertexId);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axes.xy * q.x + g.axes.zw * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.color = g.colorOpacity.rgb;
  o.conicOpacity = float4(g.conicCutoff.xyz, g.colorOpacity.a);
  o.alphaCutPower = g.conicCutoff.w;
  o.ndcDepth = saturate(g.clipPos.z / max(g.clipPos.w, 1e-6));
  o.viewDistance = g.colorOpacity.x;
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
  const float2 q = QuadCorner(vertexId);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axes.xy * q.x + g.axes.zw * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.conicOpacity = float4(g.conicCutoff.xyz, g.colorOpacity.a);
  const float2 ndcXY = g.clipPos.xy / g.clipPos.w;
  o.centerPixel = float2((ndcXY.x + 1.0) / gNdcX, (1.0 - ndcXY.y) / gNdcY);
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

  const float power = -4.0f * r2;
  if (power < i.alphaCutPower) {
    discard;
  }

  float alpha = min(0.99f, saturate(i.conicOpacity.w) * exp(power));
  if (alpha < kAlphaCut) {
    discard;
  }

  if (gRenderType == 1u) {
    return float4(1.0f, 1.0f, 1.0f, alpha);
  }
  if (gRenderType == 2u) {
    const float depth = 1.0f - saturate(i.viewDistance / 10.0f);
    return float4(depth, depth, depth, alpha);
  }

  float3 color = i.color;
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
