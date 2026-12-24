// d3d11 scenes: world-space normal and position for per-pixel lighting
cbuffer scene : register(b0) { float4x4 wvp; float4x4 world; };
struct VSO { float4 pos : SV_Position; float2 uv : TEXCOORD0; float3 nrm : TEXCOORD1; float3 wpos : TEXCOORD2; };
VSO main(float3 pos : POSITION, float3 nrm : NORMAL, float2 uv : TEXCOORD0)
{
    VSO o;
    o.pos = mul(float4(pos, 1.0), wvp);
    o.nrm = mul(float4(nrm, 0.0), world).xyz;
    o.wpos = mul(float4(pos, 1.0), world).xyz;
    o.uv = uv;
    return o;
}
