#include "gaussian_projection.hlsli"

StructuredBuffer<uint> gSortedSceneIndices : register(t1);
StructuredBuffer<ChunkPrepGpu> gChunkPrep : register(t2);
StructuredBuffer<uint> gSceneIndexToChunk : register(t3);

uint ShCoefficientCount(uint degree) {
  if (degree == 0u) {
    return 1u;
  }
  if (degree == 1u) {
    return 4u;
  }
  if (degree == 2u) {
    return 9u;
  }
  return 16u;
}

float3 EvalSh(float3 baseColor, float sh[45], float3 dir, uint degree) {
  float x = dir.x;
  float y = dir.y;
  float z = dir.z;

  float b[16];
  b[0] = 0.28209479177387814;
  b[1] = -0.4886025119029199 * y;
  b[2] = 0.4886025119029199 * z;
  b[3] = -0.4886025119029199 * x;
  b[4] = 1.0925484305920792 * x * y;
  b[5] = -1.0925484305920792 * y * z;
  b[6] = 0.31539156525252005 * (3.0 * z * z - 1.0);
  b[7] = -1.0925484305920792 * x * z;
  b[8] = 0.5462742152960396 * (x * x - y * y);
  b[9] = -0.5900435899266435 * y * (3.0 * x * x - y * y);
  b[10] = 2.890611442640554 * x * y * z;
  b[11] = -0.4570457994644658 * y * (5.0 * z * z - 1.0);
  b[12] = 0.3731763325901154 * z * (5.0 * z * z - 3.0);
  b[13] = -0.4570457994644658 * x * (5.0 * z * z - 1.0);
  b[14] = 1.445305721320277 * z * (x * x - y * y);
  b[15] = -0.5900435899266435 * x * (x * x - 3.0 * y * y);

  float3 c = baseColor;
  const uint coeffCount = ShCoefficientCount(degree);
  [unroll]
  for (uint i = 1u; i < 16u; ++i) {
    if (i >= coeffCount) {
      break;
    }
    const uint ci = i - 1u;
    c.x += sh[ci] * b[i];
    c.y += sh[15u + ci] * b[i];
    c.z += sh[30u + ci] * b[i];
  }
  return c;
}

float3 EvaluateGaussianColor(uint sceneIndex, ProjectedGaussian g) {
  if (gShadingDegree == 0u) {
    return saturate(g.dcColor);
  }

  float sh[45];
  DecodeSceneGaussianShRest(sceneIndex, sh);
  float3 viewDelta = g.position - gCameraPos;
  float len2 = dot(viewDelta, viewDelta);
  float3 viewDir = len2 > 1e-10 ? normalize(viewDelta) : float3(0, 0, 1);
  return saturate(EvalSh(g.dcColor, sh, viewDir, gShadingDegree));
}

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

bool BuildRasterGaussian(uint sceneIndex, out ProjectedGaussian outG) {
  outG = (ProjectedGaussian)0;
  if (sceneIndex >= gSceneCount) {
    return false;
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

  return ProjectGaussian(sceneIndex, sp, outG);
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

BeautyVSOut VSMainBeauty(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  BeautyVSOut o = (BeautyVSOut)0;
  const uint sceneIndex = gSortedSceneIndices[instanceId];
  ProjectedGaussian g;
  if (!BuildRasterGaussian(sceneIndex, g)) {
    o.position = float4(0, 0, 0, 0);
    return o;
  }
  const float2 q = QuadCorner(vertexId);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axisU * q.x + g.axisV * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.color = EvaluateGaussianColor(sceneIndex, g);
  o.conicOpacity = float4(g.conic, g.opacity);
  o.alphaCutPower = g.alphaCutPower;
  o.ndcDepth = saturate(g.clipPos.z / max(g.clipPos.w, 1e-6));
  o.viewDistance = g.viewDistance;
  return o;
}

DepthVSOut VSMainDepth(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
  DepthVSOut o = (DepthVSOut)0;
  const uint sceneIndex = gSortedSceneIndices[instanceId];
  ProjectedGaussian g;
  if (!BuildRasterGaussian(sceneIndex, g)) {
    o.position = float4(0, 0, 0, 0);
    return o;
  }
  const float2 q = QuadCorner(vertexId);
  const float2 ndcCenter = g.clipPos.xy / max(g.clipPos.w, 1e-6);
  const float2 ndc = ndcCenter + g.axisU * q.x + g.axisV * q.y;
  o.position = float4(ndc * g.clipPos.w, g.clipPos.z, g.clipPos.w);
  o.local = q;
  o.conicOpacity = float4(g.conic, g.opacity);
  o.centerPixel = g.centerPixel;
  o.ndcDepth = saturate(g.clipPos.z / max(g.clipPos.w, 1e-6));
  o.alphaCutPower = g.alphaCutPower;
  return o;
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
