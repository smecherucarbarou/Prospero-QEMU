/* SPDX-License-Identifier: MIT */
/* Authored observation-only monitor regression (MIT). */
        .text
        .code32
        .globl _start, watch_store, watch_read, watch_byte, no_access
_start:
        .long 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
        .long _start, _start, end, end, entry
entry:
        cli
        mov $0x80000, %esp
        mov $0x11223344, %eax
        mov $3, %ecx
watch_store:
        mov %eax, 0x200000
        inc %eax
        loop watch_store
watch_read:
        mov 0x200000, %edx
        cmp $0x11223346, %edx
        jne fail
watch_byte:
        movb $0xa5, 0x200004
        cmpb $0xa5, 0x200004
        jne fail
no_access:
        nop
        mov $'M', %eax
        mov %eax, 0xc1010104
        mov $0x77, %eax
        vmmcall
fail:
        hlt
        jmp fail
end:
