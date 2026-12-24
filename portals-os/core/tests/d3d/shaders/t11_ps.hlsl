// dxbctest: a pixel shader with textures, a loop with an integer bound from a constant buffer, branches, discard
cbuffer params : register(b1) { float4 tint; int count; float threshold; float2 pad; };
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t3);
SamplerState smp0 : register(s0);
SamplerState smp1 : register(s2);
struct PSI { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; float3 extra : TEXCOORD1; };
float4 main(PSI i) : SV_Target
{
    float4 a = tex0.Sample(smp0, i.uv);
    float4 b = tex1.SampleLevel(smp1, i.uv * 0.5, 2.0);
    float acc = 0.0;
    for (int k = 0; k < count; k++) { acc += i.col.x; if (acc > 1.0) break; }
    float3 m = float3(min(i.extra.x, i.extra.y), max(i.extra.x, i.extra.y), frac(i.extra.z * 3.0));
    float sel = i.col.y > threshold ? a.x : b.y;
    if (i.col.z < 0.2) discard;
    float4 r = float4(m, acc) * tint + float4(sel, floor(i.extra.y * 4.0), exp2(i.col.w), log2(i.col.w + 1.0));
    r.xy += i.pos.xy * 0.01;
    r.z += saturate(dot(a.xyz, b.xyz)) + rsqrt(i.col.w + 1.0);
    return r;
}
