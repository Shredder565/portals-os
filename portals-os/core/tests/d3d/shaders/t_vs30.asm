; vs_3_0: declared outputs, texldl, sincos, mova
vs_3_0
dcl_position v0
dcl_normal v1
dcl_texcoord v2
dcl_position o0
dcl_color0 o1
dcl_texcoord0 o2
dcl_texcoord3 o3
dcl_normal o4
dcl_fog o5
dcl_psize o6
dcl_2d s0
def c8, 2.0, 0.5, 0.0, 1.0
dp4 o0.x, v0, c0
dp4 o0.y, v0, c1
dp4 o0.z, v0, c2
dp4 o0.w, v0, c3
mul o1, v1, c8.x        ; not clamped in 3.0
sincos r0.xy, v2.x
mov r0.zw, c8.zwzw
mov o2, r0
mov r1, v2
mov r1.w, c8.z
texldl r2, r1, s0
mov o3, r2
mova a0.x, v2.y
mov o4, c[a0.x + 4]
mov o5, v2.x
mov o6, c8.x
