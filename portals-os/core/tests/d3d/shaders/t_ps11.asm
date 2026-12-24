; ps_1_1: stages, modifiers, result shift
ps_1_1
def c2, 0.25, 0.5, 0.75, 1.0
tex t0
texcoord t1
mul r0, t0, v0
add_sat r1, r0, t1_bias
mul_x2 r0.rgb, r1, c2
+mov r0.a, 1-v1.a
lrp r0.rgb, v1.a, r0, c0
