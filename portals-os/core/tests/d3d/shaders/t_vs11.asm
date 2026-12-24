; vs_1_1: transform, constants from def, colour clamp, a0 addressing
vs_1_1
dcl_position v0
dcl_color v1
dcl_texcoord v2
def c8, 2.0, 0.5, -1.0, 3.0
m4x4 oPos, v0, c0
mul r0, v1, c8.x        ; 2 * colour: clamped on output
mov oD0, r0
mad oT0, v2, c8.y, c8.z
mov a0.x, v2.x          ; floor(v2.x) in 0..3
mov oT1, c[a0.x + 4]
mov oFog, v1.x
mov oPts, c8.w
