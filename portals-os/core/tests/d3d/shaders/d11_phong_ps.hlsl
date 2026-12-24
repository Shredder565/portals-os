// d3d11 scenes: Blinn-Phong with a texture; the constants sit in buffer b1
cbuffer light : register(b1) { float4 lightdir; float4 eye; float4 tint; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct PSI { float4 pos : SV_Position; float2 uv : TEXCOORD0; float3 nrm : TEXCOORD1; float3 wpos : TEXCOORD2; };
float4 main(PSI i) : SV_Target
{
    float3 n = normalize(i.nrm);
    float3 l = -normalize(lightdir.xyz);
    float3 v = normalize(eye.xyz - i.wpos);
    float d = saturate(dot(n, l));
    float3 h = normalize(l + v);
    float s = pow(saturate(dot(n, h)), 40.0);
    float4 c = tex.Sample(smp, i.uv) * tint;
    return float4(c.rgb * (0.25 + d) + 0.6 * s, c.a);
}
