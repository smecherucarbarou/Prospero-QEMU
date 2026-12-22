/* SPDX-License-Identifier: MIT */
/* Authored MSR regression (MIT): AMD Interrupt Pending C001_0055 reads 0
 * and accepts the C1E-workaround write without #GP on the prospero CPU.
 * Without an IDT a #GP would triple-fault and the console stays empty. */
        .text
        .code32
        .globl _start
_start:
        .long 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
        .long _start, _start, end, end, entry
entry:
        cli
        mov $0x80000, %esp
        mov $0xc0010055, %ecx
        mov $0xffffffff, %eax
        mov $0xffffffff, %edx
        rdmsr
        or %edx, %eax
        jnz fail
        and $0xe7ffffff, %eax           /* the kernel clears bits 28:27 */
        wrmsr
        mov $'I', %eax
        mov %eax, 0xc1010104
        mov $0x77, %eax
        vmmcall
fail:
        hlt
        jmp fail
end:
