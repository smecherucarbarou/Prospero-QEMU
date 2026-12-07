/* SPDX-License-Identifier: MIT */
    .section .multiboot,"a"
    .align 4
    .long 0x1badb002, 3, -(0x1badb002 + 3)
    .text
    .code32
    .globl _start
_start:
    cli
    cld
    mov $0x80000, %esp
    call openfw_nand_fixture
    mov %eax, 0x210000
    test %eax, %eax
    mov $'G', %eax
    jz 1f
    mov $'F', %eax
1:  mov %eax, 0xc1010104
    mov $0x77, %eax
    vmmcall
2:  hlt
    jmp 2b
