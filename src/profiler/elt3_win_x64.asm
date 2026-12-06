; CoreCLR v10.0.12 Windows x64 (WINDOWS_AMD64_ABI) direct ELT3 fast-path stubs.
; See dotnet/runtime src/coreclr/jit/codegenxarch.cpp, targetamd64.h, & vm/amd64/AsmHelpers.asm:
;   Enter / Leave / Tailcall:
;     rcx = clientInfo (FnEntry*), rdx = profiledRsp
;     Must preserve: Win64 callee-saved (rbx, rbp, rsi, rdi, r12-r15, xmm6-xmm15), rax, xmm0
;     Scratch: rcx, rdx, r8, r9, r10, r11, xmm1-xmm5

EXTERN g_tracerFastFlags:BYTE
EXTERN _tls_index:DWORD
EXTERN g_tlState:QWORD
EXTERN TracerOnEnterSlow:PROC
EXTERN TracerOnExitSlow:PROC
EXTERN TracerOnTailcallSlow:PROC

PUBLIC EnterStub3
PUBLIC ExitStub3
PUBLIC TailcallStub3

FN_RESOLVED_OFF   EQU 8
TS_DEPTH_OFF      EQU 0
TS_FRAMES_OFF     EQU 64
FRAME_SHIFT       EQU 5
FRAME_PAYLOAD_OFF EQU 8
FRAME_TICKS_OFF   EQU 16
MAX_OPEN_FRAMES   EQU 2048
TEB_TLS_PTR_OFF   EQU 58h

_TEXT SEGMENT

ALIGN 16
EnterStub3 PROC
    cmp     BYTE PTR [g_tracerFastFlags], 0
    jne     EnterStub3Slow

    cmp     DWORD PTR [rcx + FN_RESOLVED_OFF], 0
    je      EnterStub3Slow

    mov     r9d, [_tls_index]
    mov     r8, gs:[TEB_TLS_PTR_OFF]
    mov     r8, [r8 + r9 * 8]
    mov     r9d, SECTIONREL g_tlState
    mov     r8, [r8 + r9]
    test    r8, r8
    jz      EnterStub3Slow

    mov     r9d, DWORD PTR [r8 + TS_DEPTH_OFF]
    cmp     r9d, MAX_OPEN_FRAMES
    jae     enter_overflow

    mov     r10, rax
    rdtsc
    shl     rdx, 32
    or      rax, rdx

    mov     r11, r9
    shl     r11, FRAME_SHIFT
    lea     r11, [r8 + r11 + TS_FRAMES_OFF]

    inc     r9d
    mov     rdx, QWORD PTR [r11]
    inc     rdx
    mov     QWORD PTR [r11], rdx
    mov     QWORD PTR [r11 + FRAME_PAYLOAD_OFF], rcx
    mov     QWORD PTR [r11 + FRAME_TICKS_OFF], rax
    inc     rdx
    mov     QWORD PTR [r11], rdx
    mov     DWORD PTR [r8 + TS_DEPTH_OFF], r9d

    mov     rax, r10
    ret

enter_overflow:
    inc     r9d
    mov     DWORD PTR [r8 + TS_DEPTH_OFF], r9d
    ret
EnterStub3 ENDP

ALIGN 16
EnterStub3Slow PROC FRAME
    push    rax
    .pushreg rax
    sub     rsp, 30h
    .allocstack 30h
    movdqa  [rsp + 20h], xmm0
    .savexmm128 xmm0, 20h
    .endprolog

    call    TracerOnEnterSlow

    movdqa  xmm0, [rsp + 20h]
    add     rsp, 30h
    pop     rax
    ret
EnterStub3Slow ENDP

ALIGN 16
ExitStub3 PROC
    test    BYTE PTR [g_tracerFastFlags], 1
    jnz     ExitStub3Slow

    mov     r9d, [_tls_index]
    mov     r8, gs:[TEB_TLS_PTR_OFF]
    mov     r8, [r8 + r9 * 8]
    mov     r9d, SECTIONREL g_tlState
    mov     r8, [r8 + r9]
    test    r8, r8
    jz      exit_done

    mov     r9d, DWORD PTR [r8 + TS_DEPTH_OFF]
    test    r9d, r9d
    jz      exit_done
    dec     r9d
    mov     DWORD PTR [r8 + TS_DEPTH_OFF], r9d
exit_done:
    ret
ExitStub3 ENDP

ALIGN 16
ExitStub3Slow PROC FRAME
    push    rax
    .pushreg rax
    sub     rsp, 30h
    .allocstack 30h
    movdqa  [rsp + 20h], xmm0
    .savexmm128 xmm0, 20h
    .endprolog

    call    TracerOnExitSlow

    movdqa  xmm0, [rsp + 20h]
    add     rsp, 30h
    pop     rax
    ret
ExitStub3Slow ENDP

ALIGN 16
TailcallStub3 PROC
    test    BYTE PTR [g_tracerFastFlags], 1
    jnz     TailcallStub3Slow

    mov     r9d, [_tls_index]
    mov     r8, gs:[TEB_TLS_PTR_OFF]
    mov     r8, [r8 + r9 * 8]
    mov     r9d, SECTIONREL g_tlState
    mov     r8, [r8 + r9]
    test    r8, r8
    jz      tailcall_done

    mov     r9d, DWORD PTR [r8 + TS_DEPTH_OFF]
    test    r9d, r9d
    jz      tailcall_done
    dec     r9d
    mov     DWORD PTR [r8 + TS_DEPTH_OFF], r9d
tailcall_done:
    ret
TailcallStub3 ENDP

ALIGN 16
TailcallStub3Slow PROC FRAME
    push    rax
    .pushreg rax
    sub     rsp, 30h
    .allocstack 30h
    movdqa  [rsp + 20h], xmm0
    .savexmm128 xmm0, 20h
    .endprolog

    call    TracerOnTailcallSlow

    movdqa  xmm0, [rsp + 20h]
    add     rsp, 30h
    pop     rax
    ret
TailcallStub3Slow ENDP

_TEXT ENDS
END
