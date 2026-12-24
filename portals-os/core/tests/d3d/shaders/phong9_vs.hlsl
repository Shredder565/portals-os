// Direct3D 9 vertex shader of the "shader" scenes (tests/d3d/scenes): world-space normal and position for per-pixel lighting
float4x4 wvp : register(c0);
float4x4 world : register(c4);
struct VSO { float4 pos : POSITION; float2 uv : TEXCOORD0; float3 nrm : TEXCOORD1; float3 wpos : TEXCOORD2; };
VSO main(float4 pos : POSITION, float3 nrm : NORMAL, float2 uv : TEXCOORD0)
{
    VSO o;
    o.pos = mul(pos, wvp);
    o.nrm = mul(float4(nrm, 0.0), world).xyz;
    o.wpos = mul(pos, world).xyz;
    o.uv = uv;
    return o;
}
