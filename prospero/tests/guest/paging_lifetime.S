/* Authored architectural reproduction: 16 KiB region built from four
 * x86 4 KiB PTEs; demand fault, CR0.WP, remap and TLB invalidation.
 * This isolates CPU behavior; it is not a reproduction of RTLD EFAULT.
 * SPDX-License-Identifier: MIT */
#define PML4 0x200000
#define PDPT 0x201000
#define PD   0x202000
#define PT   0x203000
#define VA   0x400000
    .text
    .code32
    .globl _start
_start:
    .long 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
    .long _start, _start, end, end, entry
entry:
    cli
    mov $0x80000, %esp
    mov $PML4, %edi
    xor %eax, %eax
    mov $4096, %ecx
    rep stosl
    movl $(PDPT | 3), PML4
    movl $(PD | 3), PDPT
    movl $0x83, PD
    movl $0x200083, PD+8
    movl $(PT | 3), PD+16
    xor %esi, %esi
1:
    mov %esi, %eax
    shl $12, %eax
    add $0x300003, %eax
    mov %eax, PT(,%esi,8)
    and $-4096, %eax
    mov %esi, %edx
    add $0x11110000, %edx
    mov %edx, (%eax)
    inc %esi
    cmp $4, %esi
    jne 1b
    movl $0x22223333, 0x304000
    lgdt gdtr
    mov $0x20, %eax
    mov %eax, %cr4
    mov $PML4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80010000, %eax
    mov %eax, %cr0
    ljmp $0x18, $longmode
    .code64
longmode:
    lea fault(%rip), %rax
    lea idt+14*16(%rip), %rdi
    mov %ax, (%rdi)
    movw $0x18, 2(%rdi)
    movw $0x8e00, 4(%rdi)
    shr $16, %rax
    mov %ax, 6(%rdi)
    shr $16, %rax
    mov %eax, 8(%rdi)
    lidt idtr(%rip)
    xor %esi, %esi
2:
    mov %esi, %eax
    shl $12, %eax
    add $VA, %eax
    mov (%rax), %edx
    lea 0x11110000(%rsi), %ecx
    cmp %edx, %ecx
    jne fail
    inc %esi
    cmp $4, %esi
    jne 2b
    mov $'M', %al
    out %al, $0xe9
    /* A missing page must fault; handler supplies a different physical page. */
    movq $0, PT
    invlpg (VA)
    movl $0, expected_error(%rip)
    mov VA, %eax
    cmp $0x22223333, %eax
    jne fail
    cmpl $1, faults(%rip)
    jne fail
    mov $'D', %al
    out %al, $0xe9
    /* Kernel writes to a readonly mapping must respect CR0.WP. */
    movq $0x304001, PT
    invlpg (VA)
    movl $3, expected_error(%rip)
    movl $0x55667788, VA
    cmpl $2, faults(%rip)
    jne fail
    cmpl $0x55667788, 0x304000
    jne fail
    mov $'W', %al
    out %al, $0xe9
    /* Reuse the virtual page, first flushing CR3, then using INVLPG. */
    movq $0x300003, PT
    mov %cr3, %rax
    mov %rax, %cr3
    cmpl $0x11110000, VA
    jne fail
    movq $0x304003, PT
    invlpg (VA)
    cmpl $0x55667788, VA
    jne fail
    mov $'T', %al
    out %al, $0xe9
    mov $0x77, %eax
    vmmcall
fail:
    mov $'F', %al
    out %al, $0xe9
3:  hlt
    jmp 3b
fault:
    push %rax
    mov %cr2, %rax
    cmp $VA, %rax
    jne fail
    mov 8(%rsp), %eax
    cmp expected_error(%rip), %eax
    jne fail
    incl faults(%rip)
    movq $0x304003, PT
    invlpg (VA)
    pop %rax
    add $8, %rsp
    iretq
    .balign 8
gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff, 0x00af9a000000ffff
gdtr:
    .word 31
    .long gdt
idtr:
    .word 16*15-1
    .quad idt
expected_error: .long 0
faults: .long 0
    .balign 16
idt: .zero 16*15
end:
