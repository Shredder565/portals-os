// d3d11 scenes: clip-space position and a vertex colour
struct VSO { float4 pos : SV_Position; float4 col : COLOR0; };
VSO main(float3 pos : POSITION, float4 col : COLOR0) { VSO o; o.pos = float4(pos, 1.0); o.col = col; return o; }
