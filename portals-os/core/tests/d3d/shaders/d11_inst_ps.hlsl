// d3d11 scenes: instanced cubes - Lambert on the instance colour
cbuffer light : register(b1) { float4 lightdir; };
float4 main(float4 pos : SV_Position, float4 col : COLOR0, float3 nrm : TEXCOORD0) : SV_Target
{
    float d = saturate(dot(normalize(nrm), -normalize(lightdir.xyz)));
    return float4(col.rgb * (0.25 + 0.75 * d), col.a);
}
