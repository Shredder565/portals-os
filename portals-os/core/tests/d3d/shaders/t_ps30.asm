; ps_3_0: semantics on inputs, vPos, vFace, loop, derivatives, texldl / texldd, depth
ps_3_0
dcl_texcoord0 v0
dcl_color0 v1
dcl_normal0 v2
dcl_2d s2
def c8, 0.0, 1.0, 0.125, 0.5
defi i0, 4, 0, 1, 0
mov r0, c8.x
rep i0
  add r0.x, r0.x, v0.x
  if_ge r0.x, c8.y
    break
  endif
  add r0.y, r0.y, c8.z
endrep
dsx r1.xy, v0
dsy r1.zw, v0
mov r2, v0
texldl r3, r2, s2
texldd r4, v0, s2, r1.xyxy, r1.zwzw
mul r5.xy, vPos, c8.z
mov r5.z, vFace.x
mov r5.w, c8.y
add r6, r3, r4
mad r6, r5, v1, r6
add r6, r6, v2
add oC0, r6, r0
mul r7, r1, c8.w
mov oC1, r7
mov oDepth, c8.w
