; SPDX-License-Identifier: MIT
; Independent architectural experiment. No Sony code, addresses or structures.
BITS 32
DEFAULT ABS
ORG 0x100000
header:
    dd 0x1badb002, 0x10003, -(0x1badb002+0x10003)
    dd header, header, image_end, image_end, entry
entry:
    cli
    cld
    mov esp, 0x90000
    xor eax, eax
    mov edi, 0x70000
    mov ecx, 0x6000/4
    rep stosd
    mov dword [0x70000], 0x71003
    mov dword [0x70800], 0x71003 ; high canonical alias, PML4[256]
    mov dword [0x71000], 0x72003
    mov dword [0x72000], 0x83 ; identity + high alias of first 2 MiB
    lgdt [gdtr]
    mov eax, 0x20
    mov cr4, eax
    mov eax, 0x70000
    mov cr3, eax
    mov ecx, 0xc0000080
    rdmsr
    or eax, 0x100
    wrmsr
    mov eax, cr0
    or eax, 0x80010000
    mov cr0, eax
    jmp 8:long_mode
BITS 64
%define BOX 0x74000
%define HIGH 0xffff800000000000
long_mode:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov gs, ax
    mov fs, ax
    mov rsp, 0x90000
    ; Populate only this synthetic guest's private test records.
    mov rax, HIGH+0x121000
    mov [0x120000], rax
    mov rax, HIGH+0x123000
    mov [0x122000], rax
    mov rax, gp
    mov edi, 13
    call gate
    mov rax, pf
    mov edi, 14
    call gate
    lidt [idtr]
    mov rax, 0x3130303253473550 ; P5GS2001
    mov [BOX], rax
    mov ecx, 0xc0000101
    xor eax, eax
    call base_write
    mov ecx, 0xc0000102
    xor eax, eax
    call base_write
    mov rax, 0x13579000
    mov cr2, rax
    mov rax, [gs:0]
    mov [BOX+16], rax
    cmp rax, [0]
    jne fail
    ; Deliberate noncanonical test pointer, unrelated to any input image.
    mov rax, 0x0100000000000000
    lea rbx, [gp_site]
    mov [expected_rip], rbx
    mov dword [expected_vector], 13
    mov dword [resume_length], 6
gp_site:
    inc dword [rax+0x47c]
    cmp dword [BOX+24], 13
    jne fail
    cmp qword [BOX+40], 0x13579000
    jne fail
    ; Valid GS and KernelGS refer to independent, nonidentity virtual aliases.
    mov ecx, 0xc0000101
    mov rax, HIGH+0x120000
    call base_write
    mov ecx, 0xc0000102
    mov rax, HIGH+0x122000
    call base_write
    mov ax, gs
    mov [BOX+48], ax
    mov rax, [gs:0]
    inc dword [rax+0x47c]
    cmp dword [0x12147c], 1
    jne fail
    swapgs
    mov rax, [gs:0]
    inc dword [rax+0x47c]
    cmp dword [0x12347c], 1
    jne fail
    mov ax, gs
    cmp ax, [BOX+48]
    jne fail
    mov ecx, 0xc0000101
    call base_read
    mov [BOX+56], rax
    mov rbx, HIGH+0x122000
    cmp rax, rbx
    jne fail
    mov ecx, 0xc0000102
    call base_read
    mov [BOX+64], rax
    mov rbx, HIGH+0x120000
    cmp rax, rbx
    jne fail
    swapgs
    mov ecx, 0xc0000101
    mov rax, 0xffff900000000000 ; canonical, deliberately unmapped
    call base_write
    lea rbx, [pf_site]
    mov [expected_rip], rbx
    mov dword [expected_vector], 14
    mov dword [resume_length], 9
pf_site:
    mov rax, [gs:0]
    cmp dword [BOX+24], 14
    jne fail
    mov rax, 0xffff900000000000
    cmp [BOX+40], rax
    jne fail
    mov eax, [0x12147c]
    mov [BOX+72], eax
    mov eax, [0x12347c]
    mov [BOX+76], eax
    mov dword [BOX+8], 1
    mov esi, pass_msg
    jmp output
fail:
    mov dword [BOX+8], 2
    mov esi, fail_msg
output:
    lodsb
    test al, al
    jz hold
    mov dx, 0x402
    out dx, al
    jmp output
hold:
    cli
    hlt
    jmp hold
gate:
    shl edi, 4
    add edi, 0x73000
    mov [rdi], ax
    mov word [rdi+2], 8
    mov byte [rdi+5], 0x8e
    shr rax, 16
    mov [rdi+6], ax
    shr rax, 16
    mov [rdi+8], eax
    ret
base_write:
    mov rdx, rax
    shr rdx, 32
    wrmsr
    ret
base_read:
    rdmsr
    shl rdx, 32
    or rax, rdx
    ret
gp:
    mov dword [BOX+24], 13
    jmp exception
pf:
    mov dword [BOX+24], 14
exception:
    mov rbx, [rsp]
    mov [BOX+32], rbx
    test rbx, rbx
    jnz fail
    mov rbx, [rsp+8]
    cmp rbx, [expected_rip]
    jne fail
    mov ebx, [BOX+24]
    cmp ebx, [expected_vector]
    jne fail
    mov rbx, cr2
    mov [BOX+40], rbx
    inc dword [BOX+12]
    mov ebx, [resume_length]
    add [rsp+8], rbx
    add rsp, 8
    iretq
align 8
expected_rip: dq 0
expected_vector: dd 0
resume_length: dd 0
gdt: dq 0, 0x00af9a000000ffff, 0x00cf92000000ffff
gdtr: dw 23
    dq gdt
idtr: dw 4095
    dq 0x73000
pass_msg: db 'GS12:PASS',10,0
fail_msg: db 'GS12:FAIL',10,0
image_end:
