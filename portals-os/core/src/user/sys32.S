/*
 * sys32.S - the assembler part of portals.dll for 32-bit programs (i386), what
 * sys.S is for 64-bit ones: the way into the kernel, saving registers, calling
 * exception handlers, and the helpers that Microsoft's and other compilers'
 * code expects with register arguments of its own.
 *
 * Offsets into CONTEXT (i386): 0x8C gs fs es ds, 0x9C edi esi ebx edx ecx eax,
 * 0xB4 ebp eip cs eflags esp ss, 0xCC the FXSAVE image.
 */
#ifdef __i386__
    .intel_syntax noprefix
    .text

/* u64 kcall(u32 nr, const u64 *args): six 64-bit arguments (src/wow.c) */
    .globl _kcall
_kcall:
    mov eax, [esp + 4]
    mov edx, [esp + 8]
    int 0x2E
    ret

/* The registers into the CONTEXT at ecx's place on the stack: all but eip and esp. */
    .macro SAVE_CONTEXT ctx
    mov [\ctx + 0x9C], edi
    mov [\ctx + 0xA0], esi
    mov [\ctx + 0xA4], ebx
    mov [\ctx + 0xA8], edx
    mov dword ptr [\ctx + 0x8C], 0
    mov dword ptr [\ctx + 0x90], 0x43
    mov dword ptr [\ctx + 0x94], 0x23
    mov dword ptr [\ctx + 0x98], 0x23
    mov dword ptr [\ctx + 0xBC], 0x1B
    mov dword ptr [\ctx + 0xC8], 0x23
    .endm

/* void __stdcall RtlCaptureContext(CONTEXT *): the caller's registers as they are when this returns. */
    .globl _RtlCaptureContext@4
_RtlCaptureContext@4:
    push eax
    mov eax, [esp + 8]
    mov [eax + 0xAC], ecx
    SAVE_CONTEXT eax
    mov [eax + 0xB4], ebp
    pop ecx
    mov [eax + 0xB0], ecx
    mov ecx, [esp]
    mov [eax + 0xB8], ecx
    lea ecx, [esp + 8]
    mov [eax + 0xC4], ecx
    pushfd
    pop dword ptr [eax + 0xC0]
    mov dword ptr [eax], 0x10007            /* control, integer, segments */
    mov ecx, [eax + 0xAC]
    mov eax, [eax + 0xB0]
    ret 4

/* void __stdcall RaiseException(code, flags, n, args) and RtlRaiseException(record): a CONTEXT that goes on behind the call. */
    .macro RAISE args, fn
    push ebp
    mov ebp, esp
    sub esp, 716 + 4
    and esp, -16
    mov [esp + 0xAC], ecx
    mov [esp + 0xB0], eax
    SAVE_CONTEXT esp
    mov eax, [ebp]
    mov [esp + 0xB4], eax
    mov eax, [ebp + 4]
    mov [esp + 0xB8], eax
    lea eax, [ebp + 8 + \args]
    mov [esp + 0xC4], eax
    pushfd
    pop dword ptr [esp + 0xC0]              /* (POP computes the address after it has moved ESP) */
    fnstcw [esp + 0x1C]
    mov dword ptr [esp], 0x10007
    mov eax, esp
    lea ecx, [ebp + 8]
    sub esp, 8
    push ecx
    push eax
    call \fn                                /* (ctx, the arguments): does not return */
    int3
    .endm
    .globl _RaiseException@16
_RaiseException@16:
    RAISE 16, _raise_exception32
    .globl _RtlRaiseException@4
_RtlRaiseException@4:
    RAISE 4, _raise_record32

/* The kernel continues a thread here after a CPU exception: [esp] = the EXCEPTION_RECORD *, [esp + 4] = the CONTEXT *. */
    .globl _KiUserExceptionDispatcher
_KiUserExceptionDispatcher:
    cld
    call _ki_dispatch_exception
    int3

/* int exc_call_handler(rec, frame, ctx, disp, handler, guard): run a frame's handler; a registration of our own around it (guard)
 * catches what happens in it. Handlers preserve nothing that can be relied on. */
    .globl _exc_call_handler
_exc_call_handler:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    push [ebp + 12]                         /* the frame being served: exc_guard_* look at it */
    push [ebp + 28]
    push dword ptr fs:[0]
    mov fs:[0], esp
    push [ebp + 20]
    push [ebp + 16]
    push [ebp + 12]
    push [ebp + 8]
    xor ebx, ebx
    xor esi, esi
    xor edi, edi
    call [ebp + 24]
    mov esp, fs:[0]
    pop dword ptr fs:[0]
    lea esp, [ebp - 12]
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

/* u32 call_with_ebp(fn, ebp): filters, __finally blocks, destructors and catch blocks run in the frame of their function. */
    .globl _call_with_ebp
_call_with_ebp:
    push ebp
    push ebx
    push esi
    push edi
    mov eax, [esp + 20]
    mov ebp, [esp + 24]
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    call eax
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

/* void jump_with_ebp(fn, ebp, esp or 0): an __except block; it sets its stack pointer itself, or gets it. */
    .globl _jump_with_ebp
_jump_with_ebp:
    mov eax, [esp + 4]
    mov ecx, [esp + 12]
    mov ebp, [esp + 8]
    test ecx, ecx
    jz 1f
    mov esp, ecx
1:  xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    jmp eax

/* u32 call_thiscall(fn, this, arg, n): C++ member functions take "this" in ecx; n = how many stack arguments there are (0..2) */
    .globl _call_thiscall
_call_thiscall:
    push ebp
    mov ebp, esp
    mov eax, [ebp + 20]
    cmp eax, 2
    jb 1f
    push 1
1:  test eax, eax
    jz 2f
    push [ebp + 16]
2:  mov ecx, [ebp + 12]
    call [ebp + 8]
    mov esp, ebp
    pop ebp
    ret

/* __CxxFrameHandler: a disposition (record, registration, context, dispatcher) with the function's table in eax */
    .globl _cxx_frame_thunk
_cxx_frame_thunk:
    push [esp + 12]
    push [esp + 12]
    push [esp + 12]
    push eax
    call _cxx_frame_handler32
    add esp, 16
    ret

/* int _setjmp3(jmp_buf, count, unwind function, try level, data...): Ebp Ebx Edi Esi Esp Eip Registration TryLevel Cookie UnwindFunc Data[6] */
    .globl _crt__setjmp3
_crt__setjmp3:
    mov edx, [esp + 4]
    mov [edx], ebp
    mov [edx + 4], ebx
    mov [edx + 8], edi
    mov [edx + 12], esi
    lea eax, [esp + 4]
    mov [edx + 16], eax
    mov eax, [esp]
    mov [edx + 20], eax
    mov dword ptr [edx + 32], 0x56433230    /* "VC20" */
    mov dword ptr [edx + 36], 0
    mov eax, fs:[0]
    mov [edx + 24], eax
    cmp eax, -1
    jne 1f
    mov [edx + 28], eax
    jmp 4f
1:  mov ecx, [esp + 8]
    test ecx, ecx
    jnz 2f
    mov eax, [eax + 12]
    mov [edx + 28], eax
    jmp 4f
2:  mov eax, [esp + 12]
    mov [edx + 36], eax
    cmp ecx, 1
    ja 3f
    mov eax, [edx + 24]
    mov eax, [eax + 12]
    mov [edx + 28], eax
    jmp 4f
3:  mov eax, [esp + 16]
    mov [edx + 28], eax
    push esi
    push edi
    lea esi, [esp + 28]
    lea edi, [edx + 40]
    sub ecx, 2
    cmp ecx, 6
    jbe 5f
    mov ecx, 6
5:  cld
    rep movsd
    pop edi
    pop esi
4:  xor eax, eax
    ret
/* void jump_buf(jmp_buf, value): the last step of longjmp */
    .globl _jump_buf
_jump_buf:
    mov edx, [esp + 4]
    mov eax, [esp + 8]
    mov ebp, [edx]
    mov ebx, [edx + 4]
    mov edi, [edx + 8]
    mov esi, [edx + 12]
    mov esp, [edx + 16]
    jmp dword ptr [edx + 20]

/* void fiber_switch(uptr *save_sp, uptr new_sp): pool.c */
    .globl _fiber_switch
_fiber_switch:
    mov eax, [esp + 4]
    mov edx, [esp + 8]
    push ebp
    push ebx
    push esi
    push edi
    push dword ptr fs:[0]
    sub esp, 8
    stmxcsr [esp]
    fnstcw [esp + 4]
    mov [eax], esp
    mov esp, edx
    ldmxcsr [esp]
    fldcw [esp + 4]
    add esp, 8
    pop dword ptr fs:[0]
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

/* ldr.c: a traced call. eax = the trace_ent; everything else is as the program left it. */
    .globl _trace_common
_trace_common:
    push ecx
    push edx
    push eax
    lea edx, [esp + 12]
    push edx
    push eax
    call _trace_log
    add esp, 8
    pop eax
    pop edx
    pop ecx
    jmp dword ptr [eax]

/* ---- 64-bit arithmetic of Microsoft's compiler: arguments on the stack (the callee removes them), result in edx:eax ---- */
    .macro LL name, gcc
    .globl _\name
_\name:
    push [esp + 16]
    push [esp + 16]
    push [esp + 16]
    push [esp + 16]
    call _\gcc
    add esp, 16
    ret 16
    .endm
    LL ll_div, __divdi3
    LL ll_udiv, __udivdi3
    LL ll_rem, __moddi3
    LL ll_urem, __umoddi3
    .globl _ll_mul
_ll_mul:
    mov eax, [esp + 8]
    imul eax, [esp + 12]
    mov ecx, [esp + 4]
    imul ecx, [esp + 16]
    add ecx, eax
    mov eax, [esp + 4]
    mul dword ptr [esp + 12]
    add edx, ecx
    ret 16
/* quotient in edx:eax, remainder in ebx:ecx */
    .macro DVRM name, div
    .globl _\name
_\name:
    push esi
    push [esp + 20]
    push [esp + 20]
    push [esp + 20]
    push [esp + 20]
    call _\div
    add esp, 16
    push edx
    push eax
    push [esp + 28]                         /* quotient * divisor */
    push [esp + 28]
    push edx
    push eax
    call _ll_mul
    mov ecx, [esp + 16]
    mov ebx, [esp + 20]
    sub ecx, eax
    sbb ebx, edx
    pop eax
    pop edx
    pop esi
    ret 16
    .endm
    DVRM ll_dvrm, __divdi3
    DVRM ll_udvrm, __udivdi3
/* edx:eax shifted by cl */
    .globl _ll_shl, _ll_sar, _ll_shr
_ll_shl:
    cmp cl, 64
    jae 8f
    cmp cl, 32
    jae 1f
    shld edx, eax, cl
    shl eax, cl
    ret
1:  mov edx, eax
    xor eax, eax
    shl edx, cl
    ret
_ll_shr:
    cmp cl, 64
    jae 8f
    cmp cl, 32
    jae 1f
    shrd eax, edx, cl
    shr edx, cl
    ret
1:  mov eax, edx
    xor edx, edx
    shr eax, cl
    ret
8:  xor eax, eax
    xor edx, edx
    ret
_ll_sar:
    cmp cl, 64
    jae 9f
    cmp cl, 32
    jae 1f
    shrd eax, edx, cl
    sar edx, cl
    ret
1:  mov eax, edx
    sar edx, 31
    sar eax, cl
    ret
9:  sar edx, 31
    mov eax, edx
    ret

/* _ftol, _ftol2: st(0) -> edx:eax, towards zero */
    .globl _crt__ftol
_crt__ftol:
    sub esp, 12
    fnstcw [esp + 8]
    movzx eax, word ptr [esp + 8]
    or ah, 0x0C
    mov [esp + 10], ax
    fldcw [esp + 10]
    fistp qword ptr [esp]
    fldcw [esp + 8]
    mov eax, [esp]
    mov edx, [esp + 4]
    add esp, 12
    ret

/* _CIsin ...: the argument in st(0) (of two: the first in st(1)), the result there. ci_call1/2: eax = the C function */
    .globl _ci_call1, _ci_call2
_ci_call1:
    push ebp
    mov ebp, esp
    sub esp, 8
    and esp, -16
    fstp qword ptr [esp]
    call eax
    mov esp, ebp
    pop ebp
    ret
_ci_call2:
    push ebp
    mov ebp, esp
    sub esp, 16
    and esp, -16
    fstp qword ptr [esp + 8]
    fstp qword ptr [esp]
    call eax
    mov esp, ebp
    pop ebp
    ret
    .macro CI name, n
    .globl _ci_\name
_ci_\name:
    mov eax, offset _ci_fn_\name
    jmp _ci_call\n
    .endm
    CI acos, 1
    CI asin, 1
    CI atan, 1
    CI atan2, 2
    CI cos, 1
    CI cosh, 1
    CI exp, 1
    CI fmod, 2
    CI log, 1
    CI log10, 1
    CI pow, 2
    CI sin, 1
    CI sinh, 1
    CI sqrt, 1
    CI tan, 1
    CI tanh, 1

/* _chkstk, _alloca_probe: make room for eax bytes and touch every page on the way (the guard page below the stack) */
    .globl _probe_stack
_probe_stack:
    push ecx
    lea ecx, [esp + 8]
1:  cmp eax, 4096
    jb 2f
    sub ecx, 4096
    test [ecx], ecx
    sub eax, 4096
    jmp 1b
2:  sub ecx, eax
    test [ecx], ecx
    mov eax, esp
    mov esp, ecx
    mov ecx, [eax]                          /* the saved ecx, then the return address */
    push dword ptr [eax + 4]
    ret
#endif
