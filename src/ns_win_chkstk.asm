; x64 stack probe (__chkstk) for MSVC-compiled objects without vcruntime.
; Input:  RAX = requested stack allocation size in bytes.
; Output: Probes every 4 KiB page below RSP down to RSP - RAX.
;         Preserves RAX, RSP, and all non-volatile registers.
.code
PUBLIC __chkstk
PUBLIC ___chkstk_ms
PUBLIC _setjmp
PUBLIC longjmp

__chkstk PROC
    sub     rsp, 10h
    mov     [rsp], r10
    mov     [rsp + 8], r11
    xor     r11, r11
    lea     r10, [rsp + 18h]
    sub     r10, rax
    cmovb   r10, r11
    mov     r11, gs:[10h]       ; TEB.StackLimit
    cmp     r10, r11
    jae     done
    and     r10w, 0F000h
probe:
    lea     r11, [r11 - 1000h]
    mov     byte ptr [r11], 0
    cmp     r10, r11
    jne     probe
done:
    mov     r10, [rsp]
    mov     r11, [rsp + 8]
    add     rsp, 10h
    ret
__chkstk ENDP

___chkstk_ms PROC
    jmp     __chkstk
___chkstk_ms ENDP

; Minimal Windows x64 _setjmp / longjmp against MSVC's 256-byte _JUMP_BUFFER
; layout (non-volatile GPRs, RSP, RIP, MXCSR, x87 CW, and XMM6..XMM15).
; Targets pure C (/TC /EHs-c-) builds with zero vcruntime140.dll import.
_setjmp PROC
    mov     [rcx + 00h], rdx
    mov     [rcx + 08h], rbx
    lea     rax, [rsp + 8]
    mov     [rcx + 10h], rax
    mov     [rcx + 18h], rbp
    mov     [rcx + 20h], rsi
    mov     [rcx + 28h], rdi
    mov     [rcx + 30h], r12
    mov     [rcx + 38h], r13
    mov     [rcx + 40h], r14
    mov     [rcx + 48h], r15
    mov     rax, [rsp]
    mov     [rcx + 50h], rax
    stmxcsr dword ptr [rcx + 58h]
    fnstcw  word ptr [rcx + 5Ch]
    movdqu  xmmword ptr [rcx + 60h], xmm6
    movdqu  xmmword ptr [rcx + 70h], xmm7
    movdqu  xmmword ptr [rcx + 80h], xmm8
    movdqu  xmmword ptr [rcx + 90h], xmm9
    movdqu  xmmword ptr [rcx + 0A0h], xmm10
    movdqu  xmmword ptr [rcx + 0B0h], xmm11
    movdqu  xmmword ptr [rcx + 0C0h], xmm12
    movdqu  xmmword ptr [rcx + 0D0h], xmm13
    movdqu  xmmword ptr [rcx + 0E0h], xmm14
    movdqu  xmmword ptr [rcx + 0F0h], xmm15
    xor     eax, eax
    ret
_setjmp ENDP

longjmp PROC
    mov     eax, edx
    test    eax, eax
    jnz     nonzero
    mov     eax, 1
nonzero:
    mov     rbx, [rcx + 08h]
    mov     rbp, [rcx + 18h]
    mov     rsi, [rcx + 20h]
    mov     rdi, [rcx + 28h]
    mov     r12, [rcx + 30h]
    mov     r13, [rcx + 38h]
    mov     r14, [rcx + 40h]
    mov     r15, [rcx + 48h]
    ldmxcsr dword ptr [rcx + 58h]
    fnclex
    fldcw   word ptr [rcx + 5Ch]
    movdqu  xmm6,  xmmword ptr [rcx + 60h]
    movdqu  xmm7,  xmmword ptr [rcx + 70h]
    movdqu  xmm8,  xmmword ptr [rcx + 80h]
    movdqu  xmm9,  xmmword ptr [rcx + 90h]
    movdqu  xmm10, xmmword ptr [rcx + 0A0h]
    movdqu  xmm11, xmmword ptr [rcx + 0B0h]
    movdqu  xmm12, xmmword ptr [rcx + 0C0h]
    movdqu  xmm13, xmmword ptr [rcx + 0D0h]
    movdqu  xmm14, xmmword ptr [rcx + 0E0h]
    movdqu  xmm15, xmmword ptr [rcx + 0F0h]
    mov     rdx, [rcx + 50h]
    mov     rsp, [rcx + 10h]
    jmp     rdx
longjmp ENDP

END
