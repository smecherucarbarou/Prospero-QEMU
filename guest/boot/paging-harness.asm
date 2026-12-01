; SPDX-License-Identifier: MIT
; Measure one load, store, or instruction fetch after optional TLB priming.
; A real exception ends the fixture in its handler.
BITS 32
DEFAULT ABS
ORG 0x100000

%define STACK_TOP 0x111000
%define MAIL 0x111000
%define BEFORE (MAIL+48)
%define AFTER (BEFORE+23*8)

header:
    dd 0x1badb002, 0x10003, -(0x1badb002+0x10003)
    dd header, header, image_end, image_end, start
    dq access, retired
start:
    cli
    cld
    mov esp, STACK_TOP
    lgdt [gdtr]
    mov eax, 0x20                  ; CR4.PAE
    mov cr4, eax
    mov eax, TABLE_ROOT
    mov cr3, eax
    mov ecx, 0xc0000080            ; EFER.LME | EFER.NXE
    mov eax, 0x900
    xor edx, edx
    wrmsr
    mov eax, 0x80010033            ; CR0.PG | CR0.WP | CR0.PE
    mov cr0, eax
    jmp 8:long_mode

BITS 64
%macro SAVE_GPRS 1
    mov [%1+0*8], rax
    mov [%1+1*8], rbx
    mov [%1+2*8], rcx
    mov [%1+3*8], rdx
    mov [%1+4*8], rsi
    mov [%1+5*8], rdi
    mov [%1+6*8], rbp
    mov [%1+7*8], rsp
    mov [%1+8*8], r8
    mov [%1+9*8], r9
    mov [%1+10*8], r10
    mov [%1+11*8], r11
    mov [%1+12*8], r12
    mov [%1+13*8], r13
    mov [%1+14*8], r14
    mov [%1+15*8], r15
%endmacro

%macro SAVE_CONTROLS 1
    mov rax, cr0
    mov [%1+18*8], rax
    mov rax, cr2
    mov [%1+19*8], rax
    mov rax, cr3
    mov [%1+20*8], rax
    mov rax, cr4
    mov [%1+21*8], rax
    mov ecx, 0xc0000080
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [%1+22*8], rax
%endmacro

%macro SAVE_LIVE 2
    SAVE_GPRS %1
    mov rax, %2
    mov [%1+16*8], rax
    pushfq
    pop qword [%1+17*8]
    SAVE_CONTROLS %1
    mov rax, [%1+0*8]
    mov rcx, [%1+2*8]
    mov rdx, [%1+3*8]
    push qword [%1+17*8]
    popfq
%endmacro

long_mode:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, STACK_TOP
    lidt [rel idtr]
    mov edi, MAIL
    xor eax, eax
    mov ecx, 4096/8
    rep stosq
    mov rax, 'PGTEST01'
    mov [MAIL], rax
    mov qword [MAIL+8], -1
    mov rax, MEASURE_RIP
    mov [MAIL+24], rax
    mov eax, 0x80000008
    cpuid
    movzx eax, al
    mov [MAIL+40], rax
    mov eax, 0x80000001
    cpuid
    mov r10d, edx                 ; bit 26 advertises 1 GiB pages
%if TEST_1G
    bt r10d, 26
    jc .supported
    mov qword [MAIL+32], 2
    jmp dump_capture
.supported:
%endif
    mov rdi, TARGET_VA
%if ALT_ROOT || PTE_ADDRESS
    mov r8, [rdi]                 ; prime the old translation on this vCPU
    mov r9, cr3
%endif
%if ALT_ROOT
    mov eax, ALT_ROOT
    mov cr3, rax
%elif PTE_ADDRESS
    mov rax, REPLACEMENT_PTE
    mov [PTE_ADDRESS], rax
    invlpg [rdi]
%endif
    mov rax, 0xace0ace0ace0ace0
    SAVE_LIVE BEFORE, MEASURE_RIP
access:
%if ACCESS_KIND == 2
    mov [rdi], rax
%elif ACCESS_KIND == 3
    jmp rdi
%else
    mov rax, [rdi]
%endif
retired:
    SAVE_LIVE AFTER, retired
    jmp emit

gp:
    push rax
    mov qword [MAIL+8], 13
    jmp exception
pf:
    push rax
    mov qword [MAIL+8], 14
exception:
    SAVE_GPRS AFTER
    mov rax, [rsp+8]              ; hardware-pushed error code
    mov [MAIL+16], rax
    mov rax, [rsp+16]             ; hardware-pushed instruction RIP
    mov [AFTER+16*8], rax
    mov rax, [rsp+32]
    mov [AFTER+17*8], rax
    mov rax, [rsp+40]
    mov [AFTER+7*8], rax
    SAVE_CONTROLS AFTER

emit:
    mov qword [MAIL+32], 1
dump_capture:
    mov dx, 0x1830
    mov esi, MAIL
    mov ecx, 48+2*23*8
    rep outsb
    mov esi, TABLE_ROOT
    mov ecx, CAPTURE_TABLE_BYTES
    rep outsb
    mov dx, 0xf4
    mov al, 0x10
    out dx, al
    cli
    hlt

%macro GATE 1
    %assign addr (%1-$$+0x100000)
    dw addr & 0xffff, 8, 0x8e00, addr >> 16
    dd 0, 0
%endmacro

align 8
gdtr: dw 23
    dq gdt
gdt: dq 0, 0x00af9b000000ffff, 0x00cf93000000ffff ; accessed bits preset for read-only page
idtr: dw idt_end-idt-1
    dq idt
idt: times 13*16 db 0
    GATE gp
    GATE pf
idt_end:
image_end:
