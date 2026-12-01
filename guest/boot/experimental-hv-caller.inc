%ifdef HV_DESCRIPTOR_LAB
%include "descriptor-guest-requests.inc"
%elifdef HV_MAILBOX_LAB
%include "experimental-hv-mailbox-caller.inc"
%else
    mov eax,SELECTOR
    mov ebx,ABI_VERSION
    mov rcx,ARG_ADDRESS
    mov rdx,ARG_LENGTH
    mov rsi,ARG_BYTE
    mov rdi,0x8877665544332211
    mov r8,0x1122334455667788
    call test_wrapper
    mov [BOX+0x100],rax
    mov [BOX+0x108],r8
    test eax,eax
    jnz .error
    mov dword [BOX+0x110],1
    jmp guest_finished
.error:
    mov dword [BOX+0x114],1
%endif
guest_finished:
    hlt
    jmp guest_finished
test_wrapper:
    push rbp
    mov rbp,rsp
call_site:
    vmmcall
return_aftercall:
    pop rbp
    ret
unexpected_site:
    vmmcall
    jmp return_aftercall
