; Own diagnostic guest only. Never includes or jumps to any Sony bytes.
; Recover only from the two explicit, two-byte test instructions below.
    mov rdi, 0x300000
    mov rax, 0x3130545845474244 ; DBGEXT01, independent mailbox signature
    mov [rdi], rax
    mov dword [rdi+8], (debugext_cases_end-debugext_cases)/16
    mov dword [rdi+12], 0
    add rdi, 16
    lea rsi, [rel debugext_cases]
    mov r12d, (debugext_cases_end-debugext_cases)/16
debugext_next:
    mov rax, [rsi]
    mov [rdi], rax
    mov rax, [rsi+8]
    mov [rdi+8], rax
    mov rdx, rax
    shr rdx, 32
    mov ecx, [rsi+4]
    cmp dword [rsi], 0
    jne debugext_write
debugext_read:
    rdmsr
    jmp debugext_record
debugext_write:
    wrmsr
debugext_record:
    shl rdx, 32
    mov eax, eax
    or rax, rdx
    mov [rdi+16], rax
    add rdi, 64
    add rsi, 16
    dec r12d
    jnz debugext_next
    mov dword [abs 0x30000c], 1
debugext_stop:
    cli
    hlt
    jmp debugext_stop
debugext_gp:
    push rax
    mov rax, [rsp+16]           ; saved fault RIP after PUSH RAX
    cmp rax, debugext_read
    je .known
    cmp rax, debugext_write
    jne exception_stop
.known:
    mov [rdi+32], rax
    mov rax, [rsp+8]
    mov [rdi+28], eax           ; architectural error code, must be zero
    inc dword [rdi+24]
    mov rax, [rsp+32]
    mov [rdi+40], rax
    add qword [rsp+16], 2      ; own probe recovery only; no Sony recovery
    pop rax
    add rsp, 8
    iretq
align 8
debugext_cases:
%ifdef LAB_LEGACY_LBR_DISABLED
%assign bank 0x1d9
%rep 5
    dd 0, bank
    dq 0
    dd 1, bank
    dq 0
    dd 1, bank
    dq 1
%if bank == 0x1d9
%assign bank 0x1db
%else
%assign bank bank+1
%endif
%endrep
    dd 0, 0xc0000080
    dq 0
%elifdef LAB_HANDLER_DIAGNOSTICS
    dd 0, 0x1dd
    dq 0
    dd 0, 0x1de
    dq 0
%assign lab_msr 0xc0000110
%rep 8
    dd 0, lab_msr
    dq 0
%assign lab_msr lab_msr+1
%endrep
    dd 0, 0x1d9
    dq 0
    dd 0, 0xc0000080
    dq 0
%else
    dd 0, 0xc000010f
    dq 0
%assign lab_value 0
%rep 4
    dd 1, 0xc000010f
    dq lab_value
%assign lab_value lab_value+1
%endrep
    dd 1, 0xc000010f
    dq 4
    dd 1, 0xc000010f
    dq 0x18
    dd 1, 0xc000010f
    dq 0x40
    dd 1, 0xc000010f
    dq 0xffffffffffffffff
    dd 0, 0xc000010f
    dq 0
    dd 0, 0xc0000110
    dq 0
    dd 0, 0xc0000080
    dq 0
%endif
debugext_cases_end:
