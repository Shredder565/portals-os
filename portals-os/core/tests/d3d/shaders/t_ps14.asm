; ps_1_4: texld / texcrd, cnd, cmp, bx2, phase
ps_1_4
def c2, 0.25, 0.5, 0.75, 1.0
texld r0, t0
texcrd r1.rgb, t1
mov r1.a, c2.a
cmp r2, r1_bx2, r0, c2
cnd r3, r1, v0, c1
add_d2 r0, r2, r3
