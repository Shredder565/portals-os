; vs_2_0: the arithmetic instructions
vs_2_0
dcl_position v0
dcl_normal v1
dcl_texcoord v2
def c10, 0.0, 1.0, 2.0, 16.0
def c11, 0.25, -0.5, 4.0, 0.125
mov oPos, v0
lit r0, v1              ; (1, max(x,0), x>0&&y>0 ? y^w : 0, 1)
mov oT0, r0
dst r1, v0, v2          ; (1, v0.y*v2.y, v0.z, v2.w)
mov oT1, r1
nrm r2, v1
crs r3.xyz, v1, v2
mov r3.w, c10.y
mov oT2, r2
mov oT3, r3
frc r4.x, v2.x
exp r4.y, v2.y
log r4.z, v2.z
pow r4.w, v2.x, c10.z
mov oT4, r4
sgn r5, v0, r6, r7
abs r6, v0
min r7.xy, v0, v2
max r7.zw, v0, v2
slt r8.xy, v0, v2
sge r8.zw, v0, v2
add r5, r5, r6
mov oT5, r5
mov oT6, r7
mov oD0, r8
rsq r9.x, v2.z
rcp r9.y, v2.w
lrp r9.z, c11.x, v0.x, v2.x
mad r9.w, v0.x, c11.z, -c11.y
sub r9, r9, c11.w
mov oT7, r9
mov oD1, c10.yxyx
