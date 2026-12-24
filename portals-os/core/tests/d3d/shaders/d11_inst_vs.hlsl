// d3d11 scenes: instanced cubes - a per-instance offset, colour and size (three per-instance elements)
// (SV_InstanceID is exercised by unit/dxbctest.c: the HLSL compiler of the build host does not take it)
cbuffer scene : register(b0) { float4x4 viewproj; float4x4 world; };
struct VSO { float4 pos : SV_Position; float4 col : COLOR0; float3 nrm : TEXCOORD0; };
VSO main(float3 pos : POSITION, float3 nrm : NORMAL, float3 ofs : OFFSET, float4 icol : INSTCOLOR, float size : INSTSIZE)
{
    VSO o;
    float4 w = mul(float4(pos * size, 1.0), world);
    w.xyz += ofs;
    o.pos = mul(w, viewproj);
    o.nrm = mul(float4(nrm, 0.0), world).xyz;
    o.col = icol;
    return o;
}
