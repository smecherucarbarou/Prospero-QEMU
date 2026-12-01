; Original lab ABI only. All addresses are explicit fixture-owned physical RAM.
; Descriptor 00:u32 size, 04:u32 lab status, 08:u32 lab operation,
; 0c:u32 opaque, 10:u64 physical target, 18:u64 bounded length.
hv_descriptor:
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    mov r9,rcx
    test rcx,31
    jnz .alignment
    mov rdi,rcx
    mov ecx,32
    call hv_descriptor_owned_rw
    test eax,eax
    jnz .finish
    cmp dword [r9],32
    jne .argument
    cmp dword [r9+4],0
    jne .argument
    cmp rdx,1
    ja .argument
    cmp rsi,255
    ja .argument
    cmp dword [r9+8],1
    jne .unsupported
    mov r10,[r9+16]
    mov r11,[r9+24]
    mov rdi,r10
    mov rcx,r11
    call hv_descriptor_owned_rw
    test eax,eax
    jnz .finish
    mov rax,r10
    add rax,r11
    cmp r9,rax
    jae .disjoint
    lea rax,[r9+32]
    cmp r10,rax
    jb .argument
.disjoint:
    ; Save the entire private ledger before marking an in-flight transaction.
    mov rax,[BOX+0x300]
    mov [BOX+0x340],rax
    mov rax,[BOX+0x308]
    mov [BOX+0x348],rax
    mov rax,[BOX+0x310]
    mov [BOX+0x350],rax
    mov rax,[BOX+0x318]
    mov [BOX+0x358],rax
    mov qword [BOX+0x300],1
    mov [BOX+0x310],r10
    mov [BOX+0x318],r11
    xor ecx,ecx
.backup:
    mov al,[r10+rcx]
    mov [BOX+0x400+rcx],al
    inc rcx
    cmp rcx,r11
    jb .backup
    xor ecx,ecx
    mov rax,rsi
.stage:
    mov [r10+rcx],al
    inc rcx
    cmp rcx,r11
    jb .stage
transaction_staged:
    test rdx,rdx
    jnz hv_descriptor_rollback
    mov dword [r9+4],0x4c414201
    mov qword [BOX+0x300],0
    mov rax,[BOX+0x308]
    inc rax
    mov [BOX+0x308],rax
    xor eax,eax
    jmp hv_descriptor.finish
hv_descriptor_rollback:
    xor ecx,ecx
.restore:
    mov al,[BOX+0x400+rcx]
    mov [r10+rcx],al
    inc rcx
    cmp rcx,r11
    jb .restore
    mov rax,[BOX+0x340]
    mov [BOX+0x300],rax
    mov rax,[BOX+0x348]
    mov [BOX+0x308],rax
    mov rax,[BOX+0x350]
    mov [BOX+0x310],rax
    mov rax,[BOX+0x358]
    mov [BOX+0x318],rax
transaction_rolledback:
    mov eax,0x1006
    jmp hv_descriptor.finish
hv_descriptor.alignment:
    mov eax,0x1007
    jmp hv_descriptor.finish
hv_descriptor.argument:
    mov eax,0x1005
    jmp hv_descriptor.finish
hv_descriptor.unsupported:
    mov eax,0x1003
hv_descriptor.finish:
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    jmp hv_return

%include "experimental-hv-owned-rw.inc"
