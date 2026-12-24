// d3d11 scenes: a transformed, coloured, textured vertex
cbuffer xf : register(b0) { float4x4 wvp; };
struct VSO { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; };
VSO main(float3 pos : POSITION, float4 col : COLOR0, float2 uv : TEXCOORD0) { VSO o; o.pos = mul(float4(pos, 1.0), wvp); o.col = col; o.uv = uv; return o; }
