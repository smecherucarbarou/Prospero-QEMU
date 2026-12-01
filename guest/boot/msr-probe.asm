; SPDX-License-Identifier: MIT
; Independent architectural FS/GS/KernelGS write and fault-recovery test.
BITS 64
DEFAULT ABS
%include "layout.inc"
ORG KERNEL_VA
%define BOX (INFO_PHYS + 0x200)
times KERNEL_ENTRY - KERNEL_VA db 0
entry:
    cli
    cld
    mov rdi, BOX
    xor eax, eax
    mov ecx, 0x500 / 8
    rep stosq
    mov rax, 0x31303052534d3750 ; P7MSR001
    mov [BOX], rax
    mov eax, 0x80000008
    cpuid
    shr eax, 8
    and eax, 0xff
    mov [BOX+24], eax
    cmp eax, TEST_BITS
    jne fail
    ; Dedicated #GP gate; all other unexpected exceptions fail visibly.
    mov rax, gp_handler
    mov rbx, TABLES_PHYS + 0x8000 + 13*16
    mov [rbx], ax
    mov word [rbx+2], 8
    mov byte [rbx+4], 0
    mov byte [rbx+5], 0x8e
    shr rax, 16
    mov [rbx+6], ax
    shr rax, 16
    mov [rbx+8], eax
    lidt [idtr]
    mov rsi, start_msg
    call puts
    mov r14d, 0xc0000100
    mov r15, BOX+32
.msr:
    mov rbx, values
    xor r12d, r12d
.value:
    mov [BOX+20], r14d
    mov [r15], r14d
    xor eax, eax
    cmp r12d, 4
    setae al
    mov [expected_gp], eax
    mov [r15+4], eax
    mov dword [last_gp], 0
    mov qword [last_rip], 0
    mov rax, [rbx+r12*8]
    mov [r15+8], rax
    mov rdx, rax
    shr rdx, 32
    mov ecx, r14d
.write:
    wrmsr
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [r15+16], rax
    mov edx, [last_gp]
    mov [r15+28], edx
    mov rdx, [last_rip]
    mov [r15+32], rdx
    inc dword [BOX+28]
    mov edx, [expected_gp]
    cmp edx, [last_gp]
    jne fail
    test edx, edx
    jnz .rejected
    cmp rax, [rbx+r12*8]
    jne fail
    mov [last_good], rax
    jmp .ok
.rejected:
    cmp rax, [last_good] ; #GP must not modify the old base.
    jne fail
.ok:
    inc dword [BOX+12]
    add r15, 40
    inc r12d
    cmp r12d, 6
    jne .value
    inc r14d
    cmp r14d, 0xc0000103
    jne .msr
    ; Verify that valid bases actually drive memory operands and SWAPGS.
    mov ecx, 0xc0000100
    mov rax, marker_a
    call write_base
    mov rax, [fs:0]
    cmp rax, [marker_a]
    jne fail
    or dword [BOX+0x400], 1
    mov ecx, 0xc0000101
    mov rax, marker_a
    call write_base
    mov rax, [gs:0]
    cmp rax, [marker_a]
    jne fail
    or dword [BOX+0x400], 2
    mov ecx, 0xc0000102
    mov rax, DMAP_BASE+KERNEL_PHYS+marker_b-$$
    call write_base
    swapgs
    mov rax, [gs:0]
    cmp rax, [marker_b]
    jne fail
    or dword [BOX+0x400], 4
    swapgs
    mov rax, [gs:0]
    cmp rax, [marker_a]
    jne fail
    or dword [BOX+0x400], 8
    mov dword [BOX+8], 1
    mov rsi, pass_msg
    call puts
.ack:
    cmp dword [BOX+0x404], 1
    je .exit
    pause
    jmp .ack
.exit:
    mov dx, 0xf4
    mov al, 0x10
    out dx, al
    hlt
    jmp $
write_base:
    mov rdx, rax
    shr rdx, 32
    wrmsr
    ret
gp_handler:
    cmp dword [expected_gp], 1
    jne fail
    cmp qword [rsp], 0
    jne fail
    push rax
    mov rax, [rsp+16]
    mov [last_rip], rax
    cmp rax, entry.write
    jne fail
    inc dword [BOX+16]
    mov dword [last_gp], 1
    add qword [rsp+16], 2 ; Recover only from this test's 0f 30 WRMSR.
    pop rax
    add rsp, 8
    iretq
fail:
    mov dword [BOX+8], 2
    mov rsi, fail_msg
    call puts
.ack:
    cmp dword [BOX+0x404], 1
    je .exit
    pause
    jmp .ack
.exit:
    mov dx, 0xf4
    mov al, 0x11
    out dx, al
    hlt
    jmp $
puts:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    jmp puts
.done: ret
idtr: dw 4095
    dq TABLES_PHYS+0x8000
expected_gp: dd 0
last_gp: dd 0
last_good: dq 0
last_rip: dq 0
marker_a: dq 0x12345678abcddcba
marker_b: dq 0xfedcba9876543210
%if TEST_BITS == 48
values: dq 0, 0x00007fffffffffff, 0xffff800000000000, 0xffffffffffffffff
        dq 0x0000800000000000, 0xffff7fffffffffff
%else
values: dq 0, 0x00ffffffffffffff, 0xff00000000000000, 0xffffffffffffffff
        dq 0x0100000000000000, 0xfeffffffffffffff
%endif
start_msg: db 'MSR:entry64 independent architectural probe',10,0
pass_msg: db 'MSR:PASS canonical writes, six GP faults, state preserved, SWAPGS',10,0
fail_msg: db 'MSR:FAIL architectural contract',10,0
align 4096, db 0
page_a: times 4096 db 0
page_b: times 4096 db 0
