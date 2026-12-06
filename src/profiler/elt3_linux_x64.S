.intel_syntax noprefix
.text

# CoreCLR v10.0.12 Linux x64 (UNIX_AMD64_ABI) direct ELT3 fast-path stubs.
# See dotnet/runtime src/coreclr/jit/codegenxarch.cpp & targetamd64.h:
#   Enter:
#     r14 = clientInfo (FnEntry*), r15 = profiledRsp
#     Must preserve: callee-saved (rbx, rbp, r12-r15), rax, rdi, rsi, rdx, rcx, r8, r9, xmm0-xmm7
#     Scratch: r10, r11
#   Leave / Tailcall:
#     rdi = clientInfo (FnEntry*), rsi = profiledRsp
#     Must preserve: callee-saved (rbx, rbp, r12-r15), rax, rdx, xmm0, xmm1 (+ xmm2-xmm3 on slow path)
#     Scratch: rdi, rsi, rcx, r8, r9, r10, r11

.set FN_RESOLVED_OFF,   8
.set TS_DEPTH_OFF,      0
.set TS_FRAMES_OFF,     64
.set FRAME_SHIFT,       5
.set FRAME_PAYLOAD_OFF, 8
.set FRAME_TICKS_OFF,   16
.set MAX_OPEN_FRAMES,   2048

.p2align 4
.globl EnterStub3
.hidden EnterStub3
.type EnterStub3, @function
EnterStub3:
    .cfi_startproc
    cmp byte ptr [rip + g_tracerFastFlags], 0
    jne EnterStub3Slow

    cmp dword ptr [r14 + FN_RESOLVED_OFF], 0
    je EnterStub3Slow

    push rax
    .cfi_adjust_cfa_offset 8

    # %rsp % 16 == 0 here (entry %rsp % 16 == 8 minus 8-byte push rax), matching SysV TLSDESC psABI.
    # TLSDESC clobbers only rax and flags; preserves all other GPR/XMM/YMM/ZMM registers.
    lea rax, [rip + g_tlState@tlsdesc]
    call [rax + g_tlState@tlscall]
    mov r10, qword ptr fs:[rax]
    test r10, r10
    jz .Lenter_init_slow

    mov r11d, dword ptr [r10 + TS_DEPTH_OFF]
    cmp r11d, MAX_OPEN_FRAMES
    jae .Lenter_overflow

    .cfi_remember_state
    push rdx
    .cfi_adjust_cfa_offset 8

    rdtsc
    shl rdx, 32
    or rax, rdx

    mov rdx, r11
    shl rdx, FRAME_SHIFT
    lea rdx, [r10 + rdx + TS_FRAMES_OFF]

    mov r11, qword ptr [rdx]
    inc r11
    mov qword ptr [rdx], r11
    mov qword ptr [rdx + FRAME_PAYLOAD_OFF], r14
    mov qword ptr [rdx + FRAME_TICKS_OFF], rax
    inc r11
    mov qword ptr [rdx], r11
    add dword ptr [r10 + TS_DEPTH_OFF], 1

    pop rdx
    .cfi_adjust_cfa_offset -8
    pop rax
    .cfi_adjust_cfa_offset -8
    ret

.Lenter_overflow:
    .cfi_restore_state
    .cfi_remember_state
    inc r11d
    mov dword ptr [r10 + TS_DEPTH_OFF], r11d
    pop rax
    .cfi_adjust_cfa_offset -8
    ret

.Lenter_init_slow:
    .cfi_restore_state
    pop rax
    .cfi_adjust_cfa_offset -8
    jmp EnterStub3Slow
    .cfi_endproc
.size EnterStub3, .-EnterStub3

.p2align 4
.type EnterStub3Slow, @function
EnterStub3Slow:
    .cfi_startproc
    push rax
    .cfi_adjust_cfa_offset 8
    push rdi
    .cfi_adjust_cfa_offset 8
    push rsi
    .cfi_adjust_cfa_offset 8
    push rdx
    .cfi_adjust_cfa_offset 8
    push rcx
    .cfi_adjust_cfa_offset 8
    push r8
    .cfi_adjust_cfa_offset 8
    push r9
    .cfi_adjust_cfa_offset 8
    sub rsp, 128
    .cfi_adjust_cfa_offset 128

    movaps [rsp + 0], xmm0
    movaps [rsp + 16], xmm1
    movaps [rsp + 32], xmm2
    movaps [rsp + 48], xmm3
    movaps [rsp + 64], xmm4
    movaps [rsp + 80], xmm5
    movaps [rsp + 96], xmm6
    movaps [rsp + 112], xmm7

    mov rdi, r14
    call TracerOnEnterSlow

    movaps xmm7, [rsp + 112]
    movaps xmm6, [rsp + 96]
    movaps xmm5, [rsp + 80]
    movaps xmm4, [rsp + 64]
    movaps xmm3, [rsp + 48]
    movaps xmm2, [rsp + 32]
    movaps xmm1, [rsp + 16]
    movaps xmm0, [rsp + 0]

    add rsp, 128
    .cfi_adjust_cfa_offset -128
    pop r9
    .cfi_adjust_cfa_offset -8
    pop r8
    .cfi_adjust_cfa_offset -8
    pop rcx
    .cfi_adjust_cfa_offset -8
    pop rdx
    .cfi_adjust_cfa_offset -8
    pop rsi
    .cfi_adjust_cfa_offset -8
    pop rdi
    .cfi_adjust_cfa_offset -8
    pop rax
    .cfi_adjust_cfa_offset -8
    ret
    .cfi_endproc
.size EnterStub3Slow, .-EnterStub3Slow

.p2align 4
.globl ExitStub3
.hidden ExitStub3
.type ExitStub3, @function
ExitStub3:
    .cfi_startproc
    test byte ptr [rip + g_tracerFastFlags], 1
    jnz ExitStub3Slow

    push rax
    .cfi_adjust_cfa_offset 8
    # %rsp % 16 == 0 at TLSDESC call (entry %rsp % 16 == 8 minus 8-byte push rax).
    lea rax, [rip + g_tlState@tlsdesc]
    call [rax + g_tlState@tlscall]
    mov r10, qword ptr fs:[rax]
    pop rax
    .cfi_adjust_cfa_offset -8
    test r10, r10
    jz .Lexit_done
    mov r11d, dword ptr [r10 + TS_DEPTH_OFF]
    test r11d, r11d
    jz .Lexit_done
    dec r11d
    mov dword ptr [r10 + TS_DEPTH_OFF], r11d
.Lexit_done:
    ret
    .cfi_endproc
.size ExitStub3, .-ExitStub3

.p2align 4
.type ExitStub3Slow, @function
ExitStub3Slow:
    .cfi_startproc
    push rax
    .cfi_adjust_cfa_offset 8
    push rdx
    .cfi_adjust_cfa_offset 8
    sub rsp, 72
    .cfi_adjust_cfa_offset 72

    movaps [rsp + 0], xmm0
    movaps [rsp + 16], xmm1
    movaps [rsp + 32], xmm2
    movaps [rsp + 48], xmm3

    call TracerOnExitSlow

    movaps xmm3, [rsp + 48]
    movaps xmm2, [rsp + 32]
    movaps xmm1, [rsp + 16]
    movaps xmm0, [rsp + 0]

    add rsp, 72
    .cfi_adjust_cfa_offset -72
    pop rdx
    .cfi_adjust_cfa_offset -8
    pop rax
    .cfi_adjust_cfa_offset -8
    ret
    .cfi_endproc
.size ExitStub3Slow, .-ExitStub3Slow

.p2align 4
.globl TailcallStub3
.hidden TailcallStub3
.type TailcallStub3, @function
TailcallStub3:
    .cfi_startproc
    test byte ptr [rip + g_tracerFastFlags], 1
    jnz TailcallStub3Slow

    push rax
    .cfi_adjust_cfa_offset 8
    # %rsp % 16 == 0 at TLSDESC call (entry %rsp % 16 == 8 minus 8-byte push rax).
    lea rax, [rip + g_tlState@tlsdesc]
    call [rax + g_tlState@tlscall]
    mov r10, qword ptr fs:[rax]
    pop rax
    .cfi_adjust_cfa_offset -8
    test r10, r10
    jz .Ltailcall_done
    mov r11d, dword ptr [r10 + TS_DEPTH_OFF]
    test r11d, r11d
    jz .Ltailcall_done
    dec r11d
    mov dword ptr [r10 + TS_DEPTH_OFF], r11d
.Ltailcall_done:
    ret
    .cfi_endproc
.size TailcallStub3, .-TailcallStub3

.p2align 4
.type TailcallStub3Slow, @function
TailcallStub3Slow:
    .cfi_startproc
    push rax
    .cfi_adjust_cfa_offset 8
    push rdx
    .cfi_adjust_cfa_offset 8
    sub rsp, 72
    .cfi_adjust_cfa_offset 72

    movaps [rsp + 0], xmm0
    movaps [rsp + 16], xmm1
    movaps [rsp + 32], xmm2
    movaps [rsp + 48], xmm3

    call TracerOnTailcallSlow

    movaps xmm3, [rsp + 48]
    movaps xmm2, [rsp + 32]
    movaps xmm1, [rsp + 16]
    movaps xmm0, [rsp + 0]

    add rsp, 72
    .cfi_adjust_cfa_offset -72
    pop rdx
    .cfi_adjust_cfa_offset -8
    pop rax
    .cfi_adjust_cfa_offset -8
    ret
    .cfi_endproc
.size TailcallStub3Slow, .-TailcallStub3Slow

.section .note.GNU-stack,"",@progbits
