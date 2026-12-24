// Direct3D 9 pixel shader of the "shader" scenes: Blinn-Phong with a texture
float4 lightdir : register(c0);
float4 eye : register(c1);
float4 tint : register(c2);
sampler2D tex : register(s0);
float4 main(float2 uv : TEXCOORD0, float3 nrm : TEXCOORD1, float3 wpos : TEXCOORD2) : COLOR
{
    float3 n = normalize(nrm);
    float3 l = -normalize(lightdir.xyz);
    float3 v = normalize(eye.xyz - wpos);
    float d = saturate(dot(n, l));
    float3 h = normalize(l + v);
    float s = pow(saturate(dot(n, h)), 40.0);
    float4 c = tex2D(tex, uv) * tint;
    return float4(c.rgb * (0.25 + d) + 0.6 * s, c.a);
}
