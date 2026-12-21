; x64 stack probe (__chkstk) for MSVC-compiled objects without vcruntime.
; Input:  RAX = requested stack allocation size in bytes.
; Output: Probes every 4 KiB page below RSP down to RSP - RAX.
;         Preserves RAX, RSP, and all non-volatile registers.
.code
PUBLIC __chkstk
PUBLIC ___chkstk_ms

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

END
