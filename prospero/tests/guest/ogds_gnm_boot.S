/* SPDX-License-Identifier: MIT
 * Authored CPU-only comparison guest. No GPU submission or synthetic engine.
 */
    .section .text.boot,"ax"
    .code32
    .globl _start
_start:
    .long 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
    .long _start, _start, load_end, image_end, entry
entry:
    cli
    cld
    mov $0x80000, %esp
    mov $0x200000, %edi
    xor %eax, %eax
    mov $6144, %ecx
    rep stosl
    movl $0x201003, 0x200000
    xor %esi, %esi
1:
    mov %esi, %eax
    shl $12, %eax
    add $0x202003, %eax
    mov %eax, 0x201000(,%esi,8)
    inc %esi
    cmp $4, %esi
    jne 1b
    xor %esi, %esi
2:
    mov %esi, %eax
    shl $21, %eax
    or $0x83, %eax
    mov %eax, 0x202000(,%esi,8)
    inc %esi
    cmp $2048, %esi
    jne 2b
    lgdt gdtr
    mov $0x20, %eax
    mov %eax, %cr4
    mov $0x200000, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x100, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80000000, %eax
    mov %eax, %cr0
    ljmp $0x18, $longmode
    .code64
longmode:
    call ogds_gnm_fixture
    mov %eax, 0x210000
    test %eax, %eax
    mov $'G', %eax
    jz 3f
    mov $'F', %eax
3:  mov $0xc1010104, %edx
    mov %eax, (%rdx)
    mov $0x77, %eax
    vmmcall
4:  hlt
    jmp 4b
    .balign 8
gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff, 0x00af9a000000ffff
gdtr:
    .word 31
    .long gdt
