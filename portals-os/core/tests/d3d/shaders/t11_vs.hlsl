// dxbctest: a vertex shader with two constant buffers and SV_VertexID
cbuffer scene : register(b0) { float4x4 mvp; float4 offset; };
cbuffer extra : register(b2) { float4 scale; float4 table[4]; };
struct VSO { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; float3 extra : TEXCOORD1; };
VSO main(float3 pos : POSITION, float4 col : COLOR, float2 uv : TEXCOORD0, uint vid : SV_VertexID)
{
    VSO o;
    o.pos = mul(float4(pos, 1.0), mvp) + offset;
    o.col = col * scale + table[vid & 3];
    o.uv = uv * 2.0 - 1.0;
    o.extra = float3((float)vid, (float)vid * 0.5, sqrt(abs(pos.x)));
    return o;
}
