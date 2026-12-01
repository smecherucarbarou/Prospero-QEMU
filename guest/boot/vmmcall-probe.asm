; SPDX-License-Identifier: MIT
; Independent architectural experiment. No Sony code or service response.
bits 64
default abs
%include "layout.inc"
org KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
%define BOX 0x60000
%define IDT 0x65000
%define VMCB 0x68000
%define HSAVE 0x69000
%macro GATE 2
    mov rax,%2
    mov word [IDT+%1*16],ax
    mov word [IDT+%1*16+2],8
    mov word [IDT+%1*16+4],0x8e00
    shr rax,16
    mov word [IDT+%1*16+6],ax
    shr rax,16
    mov dword [IDT+%1*16+8],eax
    mov dword [IDT+%1*16+12],0
%endmacro
%macro SEG 3
    mov word [VMCB+%1],%2
    mov word [VMCB+%1+2],%3
    mov dword [VMCB+%1+4],0xffffffff
%endmacro
code_start:
    jmp start
    times 8-($-$$-(KERNEL_ENTRY-KERNEL_VA)) db 0
    dq 0x314c4c41434d4d56 ; VMMCALL1
    dq call_site,ud_handler,gp_handler,enable_site,vmrun_site,host_exit
start:
    cli
    cld
    GATE 6,ud_handler
    GATE 13,gp_handler
    lidt [idtr]
    mov eax,0x80000001
    cpuid
    mov [BOX],ecx
    mov eax,0x8000000a
    cpuid
    mov [BOX+4],eax
    mov [BOX+8],ebx
    mov [BOX+12],edx
%if SET_SVME
    mov ecx,0xc0000080
    rdmsr
    or eax,0x1000
enable_site:
    wrmsr
%else
enable_site:
    nop
%endif
%if NESTED
    xor eax,eax
    mov edi,VMCB
    mov ecx,0x2000/8
    rep stosq
    mov ecx,0xc0010117
    mov eax,HSAVE
    xor edx,edx
    wrmsr
    mov dword [VMCB+0x10],3 ; mandatory VMRUN and VMMCALL intercepts
    mov dword [VMCB+0x58],1 ; ASID
    SEG 0x400,16,0xc93
    SEG 0x410,8,0xa9b
    SEG 0x420,16,0xc93
    SEG 0x430,16,0xc93
    mov rax,cr4
    mov [VMCB+0x548],rax
    mov rax,cr3
    mov [VMCB+0x550],rax
    mov rax,cr0
    mov [VMCB+0x558],rax
    mov qword [VMCB+0x560],0x400
    mov dword [VMCB+0x568],0xffff0ff0
    mov ecx,0xc0000080
    rdmsr
    mov [VMCB+0x4d0],eax
    mov [VMCB+0x4d4],edx
    mov qword [VMCB+0x570],2
    mov rax,payload
    mov [VMCB+0x578],rax
    mov qword [VMCB+0x5d8],0x6bff0
    mov eax,VMCB
vmrun_site:
    vmrun
host_exit:
    hlt
    jmp host_exit
%else
vmrun_site:
host_exit:
%endif
payload:
    mov eax,SELECTOR
    mov ebx,1
    mov ecx,0x14550000
    mov edx,0x020a0000
    mov rsi,0x1122334455667788
    mov rdi,0x8877665544332211
    mov r8,0xaabbccdd12345678
call_site:
    vmmcall
    ud2 ; a successful return is never expected or emulated
ud_handler:
    hlt
    jmp ud_handler
gp_handler:
    hlt
    jmp gp_handler
idtr: dw 4095
    dq IDT
align 4096
times 8192 db 0 ; existing loader's independent alias backing
