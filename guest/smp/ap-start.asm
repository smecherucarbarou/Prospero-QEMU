; SPDX-License-Identifier: MIT
; INIT/SIPI starts here in real mode at CS=AP_START>>4, IP=0.
DEFAULT ABS
%include "protocol.inc"
%include "layout.inc"
BITS 16
ORG AP_START
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ax, 0x1000
    mov ss, ax
    mov sp, 0x8000
    lgdt [dword gdtr]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp dword 0x18:pm32
BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, AP_STACK_TOP
    mov eax, cr4
    or eax, 0x20
    mov cr4, eax
    mov eax, TABLES_PHYS
    mov cr3, eax
    mov ecx, 0xc0000080
    rdmsr
    or eax, 0x100
    wrmsr
    mov eax, cr0
    or eax, 0x80010000
    mov cr0, eax
    jmp 8:lm64
BITS 64
lm64:
    mov rsp, AP_STACK_TOP
    mov rax, [BOX+48]
    jmp rax
align 8
gdt: dq 0, 0x00af9a000000ffff, 0x00cf92000000ffff, 0x00cf9a000000ffff
gdtr: dw 31
    dd gdt
