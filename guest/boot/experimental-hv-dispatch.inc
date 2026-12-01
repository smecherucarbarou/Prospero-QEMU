; Original ABI v1 dispatcher, executed in authored SVM host mode under QEMU TCG.
; Only this VMCB has a VMMCALL intercept; no Sony selectors are implemented.
    cmp qword [VMCB+0x70],0x81
    jne rejected
    mov rax,call_site
    cmp [VMCB+0x578],rax
    jne rejected
    cmp word [rax],0x010f
    jne rejected
    cmp byte [rax+2],0xd9
    jne rejected
    cmp byte [VMCB+0x4cb],0
    jne rejected
    mov rax,[VMCB+0x4d0]
    and eax,0x1500
    cmp eax,0x1500
    jne rejected
    cmp rbx,1
    jne hv_argument_error
%include "lab-service-dispatch.inc"
%ifdef HV_DESCRIPTOR_LAB
%include "experimental-hv-descriptor.inc"
%endif
%ifdef HV_MAILBOX_LAB
%include "experimental-hv-mailbox.inc"
%include "experimental-hv-owned-rw.inc"
%endif
hv_capabilities:
%ifdef HV_DESCRIPTOR_LAB
    mov r8,7
%elifdef HV_MAILBOX_LAB
    mov r8,3+8*HLE_ENABLED
%else
    mov r8,3
%endif
    xor eax,eax
    jmp hv_return
hv_memory_fill:
    test rdx,rdx
    jz hv_range_error
    cmp rdx,256
    ja hv_range_error
    mov rax,rcx
    add rax,rdx
    jc hv_range_error
    cmp rcx,0x70000
    jb hv_range_error
    cmp rax,0x71000
    jbe .owned_rw
    cmp rcx,0x71000
    jb hv_range_error
    cmp rax,0x72000
    ja hv_range_error
    mov eax,0x1002
    jmp hv_return
.owned_rw:
    cmp rsi,255
    ja hv_argument_error
    mov [BOX+0x200],rdi
    mov [BOX+0x208],rcx
    mov [BOX+0x210],rdx
    mov rdi,rcx
    mov rcx,rdx
    mov rax,rsi
.fill:
    mov [rdi],al
    inc rdi
    dec rcx
    jnz .fill
    mov rdi,[BOX+0x200]
    mov rcx,[BOX+0x208]
    mov rdx,[BOX+0x210]
    xor eax,eax
    jmp hv_return
hv_range_error:
    mov eax,0x1001
    jmp hv_return
hv_argument_error:
    mov eax,0x1005
    jmp hv_return
hv_unsupported:
    mov eax,0x1003
hv_return:
    mov [VMCB+0x5f8],rax
    add qword [VMCB+0x578],3
    mov eax,VMCB
response_ready:
    vmrun
%ifdef HV_DESCRIPTOR_LAB
    jmp vmexit_observation
%elifdef HV_MAILBOX_LAB
    jmp vmexit_observation
%else
    jmp rejected
%endif
unsupported:
rejected:
    hlt
    jmp rejected
