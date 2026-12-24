; vs_2_x: loops with aL, rep, if / ifc / else, break, subroutines
vs_2_x
dcl_position v0
dcl_texcoord v1
def c20, 0.0, 1.0, 0.5, 3.0
defi i1, 3, 0, 0, 0
defb b1, true
mov oPos, v0
mov r0, c20.x
loop aL, i0             ; i0 = (4, 2, 1): c[2 + aL] for aL = 2..5
  add r0, r0, c[aL + 2]
endloop
mov oT0, r0
mov r1, c20.x
rep i1                  ; three times
  add r1.x, r1.x, v1.x
  if_gt r1.x, c20.w
    break
  endif
  add r1.y, r1.y, c20.y
endrep
mov oT1, r1
if b0
  mov r2, c20.y
else
  mov r2, c20.z
endif
if_lt v1.y, c20.z
  add r2.x, r2.x, c20.w
endif
call l1
callnz l2, b1
mov oT2, r2
ret
label l1
  add r2.y, r2.y, v1.x
ret
label l2
  mul r2.z, r2.z, c20.w
ret
