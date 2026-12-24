// d3d11 scenes: texture * colour
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float4 col : COLOR0, float2 uv : TEXCOORD0) : SV_Target { return tex.Sample(smp, uv) * col; }
