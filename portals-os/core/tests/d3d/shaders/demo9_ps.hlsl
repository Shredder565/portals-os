// d3d9cube demo: the fixed-function vertex pipeline's lit colour and texture coordinate, a texture, and bands that move with a constant
float4 params : register(c0);      // x: phase, y: band strength
sampler2D tex : register(s0);
float4 main(float4 col : COLOR0, float2 uv : TEXCOORD0) : COLOR
{
    float4 t = tex2D(tex, uv);
    float s = frac((uv.x + uv.y) * 2.0 + params.x);
    float band = 1.0 - params.y * abs(s * 2.0 - 1.0);
    return float4(t.rgb * col.rgb * band, 1.0);
}
