; ps_2_0: texld / texldp / texldb, dp2add, cmp, texkill, several render targets
ps_2_0
dcl v0
dcl t0
dcl t1
dcl_2d s0
dcl_cube s1
def c4, 0.5, 2.0, -0.25, 1.0
texld r0, t0, s0
texldp r1, t1, s0
texldb r2, t1, s1
dp2add r3, t0, t1, c4.x
cmp r4, t0, r0, r1
add r5, t0, c4.z
texkill r5
mad r6, r3, v0, r4
add r6, r6, r2
mov oC0, r6
mov oC1, r3
