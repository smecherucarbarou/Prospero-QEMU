/* SPDX-License-Identifier: MIT */
/*
 * Authored Multiboot test guest for the prospero machine (MIT).
 * Prints progress letters to the Titania UART, exercises the hypervisor
 * calls and PSP mailbox, then issues an unknown hypercall (must stop).
 * Like the laboratory loader, it first places the PSP function's BAR2
 * (20:00.2, behind the 00:08.1 port) at 0xfdc00000, where the mailbox is.
 */
#define TITANIA 0xc1010100
#define PSP     0xfdc10570
#define DESC    0x00200000
        .text
        .code32
        .globl _start
_start:
        .long 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
        .long _start, _start, end, end, entry
entry:
        cli
        mov $0x80000, %esp
        mov $'T', %al ; call putc
        mov $0x1f, %eax ; vmmcall
        test %eax, %eax ; jnz fail
        mov $'A', %al ; call putc
        mov $0x14, %eax ; mov $1, %ebx ; mov $0x01000000, %ecx ; mov $0x10000, %edx
        vmmcall
        test %eax, %eax ; jnz fail
        mov $'B', %al ; call putc
        call psp_bar
        /* PSP TMR set-up descriptor */
        movl $32, DESC ; movl $0, DESC+4 ; movl $1, DESC+8 ; movl $0, DESC+12
        movl $0x01000000, DESC+16 ; movl $0, DESC+20
        movl $0x10000, DESC+24 ; movl $0, DESC+28
1:      mov PSP, %eax ; test %eax, %eax ; jns 1b
        test $0xff0000, %eax ; jnz fail
        movl $DESC, PSP+4 ; movl $0, PSP+8
        movl $(0x75 << 16), PSP
        mov $1000000, %ecx
2:      mov PSP, %eax ; test $0xff0000, %eax ; jz 3f
        loop 2b
        jmp fail
3:      mov $'C', %al ; call putc
        /* 0x79 is implemented synchronous SysMail now; use an actually
         * unsupported command to check the pending/error boundary. */
        movl $(0x7f << 16), PSP
        mov $100000, %ecx
4:      mov PSP, %eax ; test $0xff0000, %eax ; jz fail
        loop 4b
        mov $'D', %al ; call putc
        mov $0x77, %eax ; vmmcall          /* unknown: VM must stop here */
        mov $'X', %al ; call putc
fail:   mov $'F', %al ; call putc
5:      hlt ; jmp 5b
cfgw:   /* eax = config address, ecx = dword value */
        mov $0xcf8, %dx ; out %eax, %dx
        mov $0xcfc, %dx ; mov %ecx, %eax ; out %eax, %dx
        ret
cfgr:   /* eax = config address -> eax */
        mov $0xcf8, %dx ; out %eax, %dx
        mov $0xcfc, %dx ; in %dx, %eax
        ret
psp_bar:
        mov $0x80004118, %eax ; call cfgr     /* 08.1 buses -> 0x20 */
        and $0xff0000ff, %eax ; or $0x00202000, %eax ; mov %eax, %ecx
        mov $0x80004118, %eax ; call cfgw
        mov $0x80004120, %eax ; mov $0xfdc0fdc0, %ecx ; call cfgw  /* window */
        mov $0x80004104, %eax ; call cfgr ; or $2, %eax ; mov %eax, %ecx
        mov $0x80004104, %eax ; call cfgw
        mov $0x80200218, %eax ; mov $0xfdc00000, %ecx ; call cfgw   /* BAR2 */
        mov $0x80200204, %eax ; call cfgr ; or $2, %eax ; mov %eax, %ecx
        mov $0x80200204, %eax ; call cfgw
        ret
putc:
        push %edx
        mov %eax, %edx
6:      testl $0x800, TITANIA+0xc ; jnz 6b
        movzbl %dl, %eax
        mov %eax, TITANIA+4
        pop %edx
        ret
end:
