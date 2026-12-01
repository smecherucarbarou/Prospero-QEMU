%ifdef HV_TMR_LAB
%include "experimental-hv-tmr.inc"
%else
; Single-vCPU authored host state in fixture RAM. All six fields are zero when idle.
%define PHASE   (BOX+0x380)
%define TARGET  (BOX+0x388)
%define LENGTH  (BOX+0x390)
%define POINTER (BOX+0x398)
%define COMMAND (BOX+0x3a0)
%define OPAQUE  (BOX+0x3a8)

hv_mailbox:
    mov r8,[PHASE]
    cmp rdx,0
    je .prepare
    cmp rdx,1
    je .submit
    cmp rdx,2
    je .poll
    cmp rdx,3
    je .rollback
.unsupported:
    mov eax,0x1003
    jmp hv_return
.state_error:
    mov eax,0x1004
    jmp hv_return
.prepare:
    test r8,r8
    jnz .state_error
    push rdi
    push rcx
    mov rdi,rcx
    mov rcx,rsi
    call hv_descriptor_owned_rw
    pop rcx
    pop rdi
    test eax,eax
    jnz hv_return
    mov [TARGET],rcx
    mov [LENGTH],rsi
    mov r8d,1
    mov [PHASE],r8
    jmp hv_return
.submit:
    cmp r8,1
    jne .state_error
    cmp rsi,0x75
    jne .unsupported
    call .descriptor
    test eax,eax
    jnz hv_return
    mov eax,[rcx+12]
    mov [OPAQUE],rax
    mov [POINTER],rcx
    mov [COMMAND],rsi
    mov r8d,2
    mov [PHASE],r8
    xor eax,eax
    jmp hv_return
.poll:
    cmp r8,2
    jne .state_error
    cmp rsi,1
    ja hv_argument_error
    cmp rcx,[POINTER]
    jne hv_argument_error
    call .descriptor
    test eax,eax
    jnz hv_return
    mov eax,[rcx+12]
    cmp rax,[OPAQUE]
    jne hv_argument_error
    test rsi,rsi
    jnz .timeout
    mov r8d,3
    jmp .clear
.timeout:
    mov r8d,4
    mov [PHASE],r8
    mov eax,0x1006
    jmp hv_return
.rollback:
    test r8,r8
    jz .state_error
    cmp r8,4
    ja .state_error
    cmp r8,3
    je .state_error
    xor r8d,r8d
.clear:
    xor eax,eax
    mov [PHASE],rax
    mov [TARGET],rax
    mov [LENGTH],rax
    mov [POINTER],rax
    mov [COMMAND],rax
    mov [OPAQUE],rax
    jmp hv_return

; RCX is the descriptor GPA. Validate before dereferencing and preserve inputs.
.descriptor:
    test rcx,31
    jnz .alignment
    push rdi
    push rcx
    mov rdi,rcx
    mov ecx,32
    call hv_descriptor_owned_rw
    pop rcx
    pop rdi
    test eax,eax
    jnz .checked
    cmp dword [rcx],32
    jne .argument
    cmp dword [rcx+4],0
    jne .argument
    cmp dword [rcx+8],1
    jne .argument
    mov rax,[TARGET]
    cmp [rcx+16],rax
    jne .argument
    mov rax,[LENGTH]
    cmp [rcx+24],rax
    jne .argument
    add rax,[TARGET]
    cmp rcx,rax
    jae .disjoint
    lea rax,[rcx+32]
    cmp [TARGET],rax
    jb .argument
.disjoint:
    xor eax,eax
.checked:
    ret
.argument:
    mov eax,0x1005
    ret
.alignment:
    mov eax,0x1007
    ret
%endif
