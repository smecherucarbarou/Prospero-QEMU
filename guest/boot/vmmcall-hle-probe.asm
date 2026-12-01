; SPDX-License-Identifier: MIT
; Authored SVM/HLE fixture only. No Sony bytes, PSP state or authorization.
bits 64
default abs
%include "layout.inc"
org KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
%define BOX 0x60000
%define IDT 0x65000
%define VMCB 0x68000
%define HSAVE 0x69000
%ifndef PAYLOAD_INIT_BASE
%define PAYLOAD_INIT_BASE BUFFER_PHYSICAL
%define PAYLOAD_INIT_BYTES BUFFER_BYTES
%endif
%macro SEG 3
    mov word [VMCB+%1],%2
    mov word [VMCB+%1+2],%3
    mov dword [VMCB+%1+4],0xffffffff
%endmacro
code_start:
    jmp start
    times 8-($-$$-(KERNEL_ENTRY-KERNEL_VA)) db 0
    dq 0x31454c48434d4d56 ; VMMCHLE1
    dq call_site,unexpected_site,vmexit_observation,response_ready,unsupported,rejected,guest_finished,ud_handler,return_aftercall,test_wrapper
%ifdef HV_DESCRIPTOR_LAB
    dq transaction_staged,transaction_rolledback
%endif
start:
    cli
    cld
    xor eax,eax
    mov edi,BOX
    mov ecx,0x1000/8
    rep stosq
    mov edi,VMCB
    mov ecx,0x2000/8
    rep stosq
    ; Owned synthetic payload is diagnostic bytes, never a TMR or PSP region.
    mov edi,PAYLOAD_INIT_BASE
    mov ecx,PAYLOAD_INIT_BYTES/8
    mov rax,0xa7a7a7a7a7a7a7a7
    rep stosq
    mov rax,ud_handler
    mov word [IDT+6*16],ax
    mov word [IDT+6*16+2],8
    mov word [IDT+6*16+4],0x8e00
    shr rax,16
    mov word [IDT+6*16+6],ax
    shr rax,16
    mov dword [IDT+6*16+8],eax
    mov dword [IDT+6*16+12],0
    lidt [idtr]
    mov ecx,0xc0000080
    rdmsr
    or eax,0x1000
    wrmsr
    mov [VMCB+0x4d0],eax
    mov [VMCB+0x4d4],edx
    mov ecx,0xc0010117
    mov eax,HSAVE
    xor edx,edx
    wrmsr
    mov dword [VMCB+0x10],1+2*HLE_ENABLED
    mov dword [VMCB+0x58],1
    SEG 0x400,16,0xc93
    SEG 0x410,8,0xa9b
    SEG 0x420,16,0xc93
    SEG 0x430,16,0xc93
    sgdt [BOX+0x40]
    movzx eax,word [BOX+0x40]
    mov [VMCB+0x464],eax
    mov rax,[BOX+0x42]
    mov [VMCB+0x468],rax
    mov dword [VMCB+0x484],4095
    mov qword [VMCB+0x488],IDT
    mov rax,cr4
    mov [VMCB+0x548],rax
    mov rax,cr3
    mov [VMCB+0x550],rax
    mov rax,cr0
    mov [VMCB+0x558],rax
    mov qword [VMCB+0x560],0x400
    mov dword [VMCB+0x568],0xffff0ff0
    mov qword [VMCB+0x570],2
    mov rax,caller
    mov [VMCB+0x578],rax
    mov qword [VMCB+0x5d8],0x6bff0
    mov eax,VMCB
    vmrun
vmexit_observation:
%ifdef EXPERIMENTAL_HV
%include "experimental-hv-dispatch.inc"
%else
    ; Only this authored VMCB/call site/selector/argument tuple is admitted.
    cmp qword [VMCB+0x70],0x81
    jne rejected
    mov rax,call_site
    cmp [VMCB+0x578],rax
    jne rejected
    cmp qword [VMCB+0x5f8],SELECTOR
    jne rejected
    cmp ebx,SUBOPERATION
    jne rejected
    cmp rcx,BUFFER_PHYSICAL
    jne rejected
    cmp rdx,BUFFER_BYTES
    jne rejected
%if RESPONSE == 0
    jmp unsupported
%else
    ; Synthetic fixture result only, not a security/device/platform response.
    mov qword [VMCB+0x5f8],RESPONSE_VALUE
    add qword [VMCB+0x578],3
    mov eax,VMCB
response_ready:
    vmrun
    jmp rejected
%endif
%if RESPONSE == 0
response_ready:
%endif
unsupported:
    hlt
    jmp unsupported
rejected:
    hlt
    jmp rejected
%endif
caller:
%ifdef EXPERIMENTAL_HV
%include "experimental-hv-caller.inc"
%else
    mov edi,SUBOPERATION
    mov esi,BUFFER_PHYSICAL
    mov edx,BUFFER_BYTES
    call test_wrapper
    mov [BOX+0x100],eax
    test eax,eax
    jnz .error
    ; A zero result merely allows descriptor preparation. Completion stays zero.
    mov dword [BOX+0x104],1
    mov dword [BOX+0x110],0x20
    mov dword [BOX+0x114],SUBOPERATION
    mov qword [BOX+0x118],BUFFER_PHYSICAL
    mov qword [BOX+0x120],BUFFER_BYTES
    jmp guest_finished
.error:
    mov dword [BOX+0x108],1
guest_finished:
    hlt
    jmp guest_finished
test_wrapper:
    push rbp
    mov rbp,rsp
    push rbx
    mov rcx,rsi
    mov ebx,edi
    mov eax,SELECTOR+BAD_SELECTOR
%if BAD_SITE
    jmp unexpected_site
%endif
call_site:
    vmmcall
return_aftercall:
    pop rbx
    pop rbp
    ret
unexpected_site:
    vmmcall
    jmp return_aftercall
%endif
ud_handler:
    hlt
    jmp ud_handler
idtr: dw 4095
    dq IDT
align 4096
times 8192 db 0
