; SPDX-License-Identifier: MIT
; Authored unprivileged Windows x64 arithmetic probe. No Sony code bytes.
bits 64
section .text
global globe_vm_math
globe_vm_math:
    ; RCX points to twelve uint64 fields; preserve Windows nonvolatile regs.
    mov rax, [rcx]
    add rax, 0x3fff
    setc dl
    movzx edx, dl
    mov [rcx+80], rdx
    and rax, -0x4000
    mov [rcx+32], rax
    mov rax, [rcx+8]
    and rax, -0x4000
    mov [rcx+40], rax
    mov rax, [rcx+16]
    mov rdx, rax
    shr rdx, 52
    mov [rcx+88], rdx
    shl rax, 12
    mov [rcx+48], rax
    add rax, [rcx]
    setc dl
    movzx edx, dl
    mov [rcx+56], rax
    mov [rcx+64], rdx
    xor edx, edx
    mov rax, [rcx+24]
    cmp rax, 10
    ja .done
    mov edx, 0x9e
    bt rdx, rax
    setc dl
    movzx edx, dl
.done:
    mov [rcx+72], rdx
    ret
