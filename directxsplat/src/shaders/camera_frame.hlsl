#pragma pack_matrix(row_major)

cbuffer FrameConstants : register(b0) {
  float4x4 viewProjection;
};

struct VSIn {
  float3 position : POSITION;
  float3 color : COLOR;
  float4 model0 : MODEL0;
  float4 model1 : MODEL1;
  float4 model2 : MODEL2;
  float4 model3 : MODEL3;
};

struct VSOut {
  float4 position : SV_Position;
  float4 color : COLOR;
};

VSOut VSCameraFrame(VSIn input) {
  float4x4 model = float4x4(input.model0, input.model1, input.model2, input.model3);
  float4 world = mul(model, float4(input.position, 1.0f));

  VSOut output;
  output.position = mul(viewProjection, world);
  output.color = float4(input.color, 1.0f);
  return output;
}

float4 PSCameraFrame(VSOut input) : SV_Target {
  return input.color;
}
