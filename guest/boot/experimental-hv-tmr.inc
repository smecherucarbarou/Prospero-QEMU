; Authored TMR profile of the existing mailbox service, single-vCPU fixture.
%define PHASE   (BOX+0x380)
%define TARGET  (BOX+0x388)
%define LENGTH  (BOX+0x390)
%define POINTER (BOX+0x398)
%define COMMAND (BOX+0x3a0)
%define OPAQUE  (BOX+0x3a8)
%define IDENT   (BOX+0x3b0)
%define COMMITTED (BOX+0x3b8)
%define PENDING (BOX+0x3c0)

hv_mailbox:
    mov r8,[PHASE]
    cmp rdx,0
    je .prepare
    cmp rdx,4
    je .validate
    cmp rdx,1
    je .submit
    cmp rdx,5
    je .await
    cmp rdx,2
    je .complete
    cmp rdx,3
    je .rollback
    test r8,r8
    jz .unsupported_phase
    cmp r8,5
    je .unsupported_phase
    cmp r8,7
    jae .unsupported_phase
    jmp .unsupported
.unsupported_phase:
    mov r8d,8
    mov [PHASE],r8
.unsupported:
    mov eax,0x1003
    jmp hv_return
.state_error:
    mov eax,0x1004
    jmp hv_return
.argument:
    mov eax,0x1005
    jmp hv_return
.prepare:
    test r8,r8
    jz .idle
    cmp r8,5
    je .idle
    cmp r8,7
    jb .state_error
.idle:
    cmp rdi,1
    je .id_ok
    cmp rdi,6
    jne .unsupported
.id_ok:
    call .interval
    test eax,eax
    jnz hv_return
    cmp rsi,0x10000
    jne .argument
    cmp rdi,1
    jne .second
    cmp rcx,0x300000
    jne .argument
    jmp .slot_ok
.second:
    cmp rcx,0x310000
    jne .argument
.slot_ok:
    mov rax,[COMMITTED]
    bt rax,rdi
    jc .state_error
    mov [TARGET],rcx
    mov [LENGTH],rsi
    mov [IDENT],rdi
    xor eax,eax
    mov [POINTER],rax
    mov [COMMAND],rax
    mov [OPAQUE],rax
    mov r8d,1
    jmp .phase_ok
.validate:
    cmp r8,1
    jne .state_error
    call .descriptor
    test eax,eax
    jnz hv_return
    mov eax,[rcx+12]
    mov [OPAQUE],rax
    mov [POINTER],rcx
    mov r8d,2
    jmp .phase_ok
.submit:
    cmp r8,2
    jne .state_error
    cmp rsi,0x75
    jne .unsupported
    call .unchanged
    test eax,eax
    jnz hv_return
    push rcx
    mov rcx,[IDENT]
    mov eax,1
    shl rax,cl
    mov [PENDING],rax
    pop rcx
    mov [COMMAND],rsi
    mov r8d,3
    jmp .phase_ok
.await:
    cmp r8,3
    jne .state_error
    mov r8d,4
    jmp .phase_ok
.complete:
    cmp r8,4
    jne .state_error
    cmp rsi,1
    ja .argument
    call .unchanged
    test eax,eax
    jnz hv_return
    test rsi,rsi
    jnz .failure
    mov rax,[PENDING]
    or [COMMITTED],rax
    xor eax,eax
    mov [PENDING],rax
    mov [COMMAND],rax
    mov r8d,5
    jmp .phase_ok
.failure:
    mov r8d,6
    mov [PHASE],r8
    mov eax,0x1006
    jmp hv_return
.rollback:
    cmp r8,1
    jb .state_error
    cmp r8,6
    ja .state_error
    cmp r8,5
    je .state_error
    xor eax,eax
    mov [TARGET],rax
    mov [LENGTH],rax
    mov [POINTER],rax
    mov [COMMAND],rax
    mov [OPAQUE],rax
    mov [IDENT],rax
    mov [PENDING],rax
    mov r8d,7
.phase_ok:
    mov [PHASE],r8
    xor eax,eax
    jmp hv_return

; RCX/RSI are a numeric interval, never dereferenced by the interval policy.
.interval:
    mov eax,0x1001
    test rsi,rsi
    jz .return
    cmp rsi,0x20000
    ja .return
    push rdx
    mov rdx,rcx
    add rdx,rsi
    jc .range_pop
    mov rax,rcx
    or rax,rsi
    test rax,0xffff
    jnz .alignment_pop
    cmp rcx,0x8b000
    jae .owned
    cmp rdx,0x80000
    jbe .owned
    mov eax,0x1008
    jmp .pop
.owned:
    cmp rcx,0x6a000
    jae .guest_ram
    cmp rdx,0x68000
    jbe .guest_ram
    mov eax,0x1008
    jmp .pop
.guest_ram:
    cmp rcx,0x300000
    jb .range_pop
    cmp rdx,0x320000
    ja .range_pop
    xor eax,eax
    jmp .pop
.alignment_pop:
    mov eax,0x1007
    jmp .pop
.range_pop:
    mov eax,0x1001
.pop:
    pop rdx
.return:
    ret

.unchanged:
    cmp rcx,[POINTER]
    jne .descriptor_argument
    call .descriptor
    test eax,eax
    jnz .return
    mov eax,[rcx+12]
    cmp rax,[OPAQUE]
    jne .descriptor_argument
    xor eax,eax
    ret
.descriptor:
    test rcx,31
    jnz .descriptor_alignment
    push rcx
    push rdi
    mov rdi,rcx
    mov ecx,32
    call hv_descriptor_owned_rw
    pop rdi
    pop rcx
    test eax,eax
    jnz .return
    cmp dword [rcx],32
    jne .descriptor_argument
    cmp dword [rcx+4],0
    jne .descriptor_argument
    mov eax,[rcx+8]
    cmp rax,[IDENT]
    jne .descriptor_argument
    mov rax,[rcx+16]
    cmp rax,[TARGET]
    jne .descriptor_argument
    mov rax,[rcx+24]
    cmp rax,[LENGTH]
    jne .descriptor_argument
    xor eax,eax
    ret
.descriptor_argument:
    mov eax,0x1005
    ret
.descriptor_alignment:
    mov eax,0x1007
    ret
