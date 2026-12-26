; SPDX-License-Identifier: MIT
; Hand-tuned x64 SSSE3 LZ4 block decompressor (LZ4_decompress_safe semantics).
; Win64 ABI: rcx=src, rdx=dst, r8d=compressedSize, r9d=maxDecompressedSize.
; Returns decompressed byte count in eax, or -1 on invalid/truncated input.

OPTION CASEMAP:NONE

EXTERN memcpy:PROC

.const
ALIGN 16
kShufLo LABEL BYTE
    DB  0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15
    DB 15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15
    DB 14,15,14,15,14,15,14,15,14,15,14,15,14,15,14,15
    DB 13,14,15,13,14,15,13,14,15,13,14,15,13,14,15,13
    DB 12,13,14,15,12,13,14,15,12,13,14,15,12,13,14,15
    DB 11,12,13,14,15,11,12,13,14,15,11,12,13,14,15,11
    DB 10,11,12,13,14,15,10,11,12,13,14,15,10,11,12,13
    DB  9,10,11,12,13,14,15, 9,10,11,12,13,14,15, 9,10
    DB  8, 9,10,11,12,13,14,15, 8, 9,10,11,12,13,14,15
kShufHi LABEL BYTE
    DB  0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15
    DB 15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15
    DB 14,15,14,15,14,15,14,15,14,15,14,15,14,15,14,15
    DB 14,15,13,14,15,13,14,15,13,14,15,13,14,15,13,14
    DB 12,13,14,15,12,13,14,15,12,13,14,15,12,13,14,15
    DB 12,13,14,15,11,12,13,14,15,11,12,13,14,15,11,12
    DB 14,15,10,11,12,13,14,15,10,11,12,13,14,15,10,11
    DB 11,12,13,14,15, 9,10,11,12,13,14,15, 9,10,11,12
    DB  8, 9,10,11,12,13,14,15, 8, 9,10,11,12,13,14,15
kShufStep LABEL BYTE
    DB 16,16,16,15,16,15,12,14,16

.code

ALIGN 16
RuLz4DecompressSafeSsse3Asm PROC FRAME
    push    rbx
    .pushreg rbx
    push    rbp
    .pushreg rbp
    push    rsi
    .pushreg rsi
    push    rdi
    .pushreg rdi
    push    r12
    .pushreg r12
    push    r13
    .pushreg r13
    push    r14
    .pushreg r14
    push    r15
    .pushreg r15
    sub     rsp, 40
    .allocstack 40
    .endprolog

    test    rcx, rcx
    jz      lz4_err
    test    rdx, rdx
    jz      lz4_err
    test    r8d, r8d
    jle     lz4_err
    test    r9d, r9d
    js      lz4_err

    mov     rsi, rcx                 ; ip = src
    mov     rdi, rdx                 ; op = dst
    mov     rbp, rdx                 ; obase = dst
    movsxd  r12, r8d
    add     r12, rcx                 ; iend
    movsxd  r13, r9d
    add     r13, rdx                 ; oend

    cmp     r8d, 20
    jl      lz4_tail
    cmp     r9d, 64
    jl      lz4_tail

    lea     r14, [r12 - 20]          ; fastIend
    lea     r15, [r13 - 64]          ; fastOend
    lea     rbx, kShufLo

    ; Hot path: litLen < 15, matchLen < 19, offset >= 8.
    ; Uses 2x GPR qword literal copy and single lea advance for ip.
    ALIGN 16
lz4_loop:
    movzx   eax, byte ptr [rsi]
    mov     r11, qword ptr [rsi + 1]
    mov     rdx, qword ptr [rsi + 9]
    mov     ecx, eax
    shr     eax, 4
    and     ecx, 15
    cmp     eax, 15
    je      lz4_ext_lit

    mov     qword ptr [rdi], r11
    mov     qword ptr [rdi + 8], rdx
    movzx   r8d, word ptr [rsi + rax + 1]
    lea     rsi, [rsi + rax + 3]
    add     rdi, rax

lz4_match:
    mov     r10, rdi
    sub     r10, r8
    cmp     r10, rbp
    jb      lz4_err
    cmp     ecx, 15
    je      lz4_ext_mat
    cmp     r8d, 8
    jb      lz4_small_off

    mov     rax, qword ptr [r10]
    mov     qword ptr [rdi], rax
    mov     r11, qword ptr [r10 + 8]
    mov     qword ptr [rdi + 8], r11
    movzx   eax, word ptr [r10 + 16]
    mov     word ptr [rdi + 16], ax
    lea     rdi, [rdi + rcx + 4]

    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

    ; Fast 1-byte literal extension (rsi <= r12 - 20 guarantees [rsi + 1] is valid).
    ALIGN 16
lz4_ext_lit:
    movzx   edx, byte ptr [rsi + 1]
    add     rsi, 2
    add     rax, rdx
    cmp     edx, 255
    je      lz4_el_slow
    lea     r9, [rsi + rax]
    lea     r10, [r12 - 32]
    cmp     r9, r10
    ja      lz4_el_chk16
    lea     r10, [rdi + rax]
    lea     r11, [r13 - 48]
    cmp     r10, r11
    ja      lz4_el_chk16

    ALIGN 16
lz4_lw32:
    movdqu  xmm0, xmmword ptr [rsi]
    movdqu  xmm1, xmmword ptr [rsi + 16]
    movdqu  xmmword ptr [rdi], xmm0
    movdqu  xmmword ptr [rdi + 16], xmm1
    add     rsi, 32
    add     rdi, 32
    cmp     rdi, r10
    jb      lz4_lw32
    mov     rsi, r9
    mov     rdi, r10
    movzx   r8d, word ptr [rsi]
    add     rsi, 2
    jmp     lz4_match

lz4_el_slow:
    mov     r9, r13
    sub     r9, rdi
lz4_el_loop:
    cmp     rsi, r12
    jae     lz4_err
    movzx   edx, byte ptr [rsi]
    inc     rsi
    add     rax, rdx
    cmp     rax, r9
    ja      lz4_err
    cmp     edx, 255
    je      lz4_el_loop
    lea     r9, [rsi + rax]

lz4_el_chk16:
    lea     r10, [r12 - 16]
    cmp     r9, r10
    ja      lz4_safe_lit
    lea     r10, [rdi + rax]
    lea     r11, [r13 - 32]
    cmp     r10, r11
    ja      lz4_safe_lit

    ALIGN 16
lz4_lw16:
    movdqu  xmm0, xmmword ptr [rsi]
    movdqu  xmmword ptr [rdi], xmm0
    add     rsi, 16
    add     rdi, 16
    cmp     rdi, r10
    jb      lz4_lw16
    mov     rsi, r9
    mov     rdi, r10
    movzx   r8d, word ptr [rsi]
    add     rsi, 2
    jmp     lz4_match

    ; Short match (4..18 bytes) with offset < 8.
    ALIGN 16
lz4_small_off:
    test    r8d, r8d
    jz      lz4_err
    mov     rax, rdi
    sub     rax, rbp
    cmp     rax, 16
    jb      lz4_so_byte
    movdqu  xmm0, xmmword ptr [rdi - 16]
    mov     rdx, r8
    shl     rdx, 4
    movdqa  xmm1, xmm0
    pshufb  xmm0, xmmword ptr [rbx + rdx]
    movdqu  xmmword ptr [rdi], xmm0
    pshufb  xmm1, xmmword ptr [rbx + rdx + 144]
    movdqu  xmmword ptr [rdi + 16], xmm1
    lea     rdi, [rdi + rcx + 4]
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_so_byte:
    add     ecx, 4
lz4_sob:
    movzx   eax, byte ptr [r10]
    inc     r10
    mov     byte ptr [rdi], al
    inc     rdi
    dec     ecx
    jnz     lz4_sob
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

    ; Extended match (>= 19 bytes).
    ALIGN 16
lz4_ext_mat:
    test    r8d, r8d
    jz      lz4_err
    movzx   edx, byte ptr [rsi]
    inc     rsi
    lea     rcx, [rdx + 19]
    cmp     edx, 255
    je      lz4_em_slow

lz4_lmlen:
    lea     r9, [rdi + rcx]
    lea     r11, [r13 - 32]
    cmp     r9, r11
    ja      lz4_lm_chk16
    cmp     r8d, 32
    jb      lz4_lm_lt32

    ALIGN 16
lz4_lm32:
    movdqu  xmm0, xmmword ptr [r10]
    movdqu  xmm1, xmmword ptr [r10 + 16]
    movdqu  xmmword ptr [rdi], xmm0
    movdqu  xmmword ptr [rdi + 16], xmm1
    add     r10, 32
    add     rdi, 32
    cmp     rdi, r9
    jb      lz4_lm32
    mov     rdi, r9
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_em_slow:
    mov     r9, r13
    sub     r9, rdi
lz4_em_loop:
    cmp     rsi, r12
    jae     lz4_err
    movzx   edx, byte ptr [rsi]
    inc     rsi
    add     rcx, rdx
    cmp     rcx, r9
    ja      lz4_err
    cmp     edx, 255
    je      lz4_em_loop
    jmp     lz4_lmlen

lz4_lm_chk16:
    lea     r11, [r13 - 16]
    cmp     r9, r11
    ja      lz4_lmne

lz4_lm_lt32:
    cmp     r8d, 16
    jb      lz4_lm_lt16
    ALIGN 16
lz4_lm16:
    movdqu  xmm0, xmmword ptr [r10]
    movdqu  xmmword ptr [rdi], xmm0
    add     r10, 16
    add     rdi, 16
    cmp     rdi, r9
    jb      lz4_lm16
    mov     rdi, r9
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_lm_lt16:
    cmp     r8d, 8
    jb      lz4_lm_lt8
    ALIGN 16
lz4_lm8:
    mov     rax, qword ptr [r10]
    mov     qword ptr [rdi], rax
    add     r10, 8
    add     rdi, 8
    cmp     rdi, r9
    jb      lz4_lm8
    mov     rdi, r9
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_lm_lt8:
    cmp     r8d, 1
    jne     lz4_lm27
    movd    xmm0, dword ptr [r10]
    pxor    xmm1, xmm1
    pshufb  xmm0, xmm1
    ALIGN 16
lz4_lm1:
    movdqu  xmmword ptr [rdi], xmm0
    add     rdi, 16
    cmp     rdi, r9
    jb      lz4_lm1
    mov     rdi, r9
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_lm27:
    mov     rax, rdi
    sub     rax, rbp
    cmp     rax, 16
    jb      lz4_lmb
    movdqu  xmm0, xmmword ptr [rdi - 16]
    mov     rdx, r8
    shl     rdx, 4
    pshufb  xmm0, xmmword ptr [rbx + rdx]
    lea     rax, kShufStep
    movzx   edx, byte ptr [rax + r8]
    ALIGN 16
lz4_lms:
    movdqu  xmmword ptr [rdi], xmm0
    add     rdi, rdx
    cmp     rdi, r9
    jb      lz4_lms
    mov     rdi, r9
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_lmb:
    movzx   eax, byte ptr [r10]
    inc     r10
    mov     byte ptr [rdi], al
    inc     rdi
    cmp     rdi, r9
    jb      lz4_lmb
    cmp     rsi, r14
    ja      lz4_tail
    cmp     rdi, r15
    jbe     lz4_loop
    jmp     lz4_tail

lz4_lmne:
    cmp     r9, r13
    ja      lz4_err
    cmp     r8d, 8
    jb      lz4_lmneb
lz4_lmneq:
    cmp     rcx, 8
    jb      lz4_lmneb
    mov     rax, qword ptr [r10]
    mov     qword ptr [rdi], rax
    add     r10, 8
    add     rdi, 8
    sub     rcx, 8
    jmp     lz4_lmneq
lz4_lmneb:
    test    rcx, rcx
    jz      lz4_tail
lz4_lmnebl:
    movzx   eax, byte ptr [r10]
    inc     r10
    mov     byte ptr [rdi], al
    inc     rdi
    dec     rcx
    jnz     lz4_lmnebl
    jmp     lz4_tail

    ; Exact bounded tail loop (final literal-only sequence and buffer ends).
    ALIGN 16
lz4_tail:
    cmp     rsi, r12
    jae     lz4_ok
    movzx   eax, byte ptr [rsi]
    inc     rsi
    mov     ecx, eax
    shr     eax, 4
    and     ecx, 15
    cmp     eax, 15
    jne     lz4_safe_lit
    mov     r9, r13
    sub     r9, rdi
lz4_tel:
    cmp     rsi, r12
    jae     lz4_err
    movzx   edx, byte ptr [rsi]
    inc     rsi
    add     rax, rdx
    cmp     rax, r9
    ja      lz4_err
    cmp     edx, 255
    je      lz4_tel

lz4_safe_lit:
    mov     r9, r12
    sub     r9, rsi
    cmp     rax, r9
    ja      lz4_err
    mov     r9, r13
    sub     r9, rdi
    cmp     rax, r9
    ja      lz4_err
    test    rax, rax
    jz      lz4_tal
    mov     r14, rcx
    mov     r15, rax
    mov     rcx, rdi
    mov     rdx, rsi
    mov     r8, rax
    call    memcpy
    add     rsi, r15
    add     rdi, r15
    mov     rcx, r14

lz4_tal:
    cmp     rsi, r12
    jae     lz4_ok
    lea     r9, [rsi + 2]
    cmp     r9, r12
    ja      lz4_err
    movzx   r8d, word ptr [rsi]
    add     rsi, 2
    test    r8d, r8d
    jz      lz4_err
    mov     r10, rdi
    sub     r10, r8
    cmp     r10, rbp
    jb      lz4_err
    add     rcx, 4
    cmp     rcx, 19
    jne     lz4_tcm
    mov     r9, r13
    sub     r9, rdi
lz4_tem:
    cmp     rsi, r12
    jae     lz4_err
    movzx   edx, byte ptr [rsi]
    inc     rsi
    add     rcx, rdx
    cmp     rcx, r9
    ja      lz4_err
    cmp     edx, 255
    je      lz4_tem

lz4_tcm:
    mov     r9, r13
    sub     r9, rdi
    cmp     rcx, r9
    ja      lz4_err
    cmp     r8d, 8
    jb      lz4_tcmb
lz4_tcmq:
    cmp     rcx, 8
    jb      lz4_tcmb
    mov     rax, qword ptr [r10]
    mov     qword ptr [rdi], rax
    add     r10, 8
    add     rdi, 8
    sub     rcx, 8
    jmp     lz4_tcmq
lz4_tcmb:
    test    rcx, rcx
    jz      lz4_tail
lz4_tcmbl:
    movzx   eax, byte ptr [r10]
    inc     r10
    mov     byte ptr [rdi], al
    inc     rdi
    dec     rcx
    jnz     lz4_tcmbl
    jmp     lz4_tail

lz4_ok:
    mov     rax, rdi
    sub     rax, rbp
    jmp     lz4_epi

lz4_err:
    mov     eax, -1

lz4_epi:
    add     rsp, 40
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbp
    pop     rbx
    ret
RuLz4DecompressSafeSsse3Asm ENDP

END
