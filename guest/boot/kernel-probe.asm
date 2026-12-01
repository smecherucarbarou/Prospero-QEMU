; SPDX-License-Identifier: MIT
; Own 64-bit payload at the reference-derived address; not Sony instructions.
BITS 64
DEFAULT ABS
%include "layout.inc"
ORG KERNEL_VA
times KERNEL_ENTRY - KERNEL_VA db 0
entry:
    cli
    cld
    ; Independent COM1 for payload milestones, alongside debugcon.
    mov dx, 0x3f9
    xor al, al
    out dx, al
    mov dx, 0x3fb
    mov al, 0x80
    out dx, al
    mov dx, 0x3f8
    mov al, 1
    out dx, al
    mov dx, 0x3f9
    xor al, al
    out dx, al
    mov dx, 0x3fb
    mov al, 3
    out dx, al
    mov rsi, msg_handoff
    call puts
    mov rax, 0x31303042414c3550 ; P5LAB001
    cmp [rdi], rax
    jne fail
    cmp dword [rdi + 8], 1
    jne fail
    cmp dword [rdi + 12], 64
    jne fail
    cmp qword [rdi + 16], KERNEL_PHYS
    jne fail
    cmp qword [rdi + 24], image_end - $$
    jne fail
    mov rax, DMAP_BASE
    cmp [rdi + 32], rax
    jne fail
    mov rax, cr3
    cmp rax, TABLES_PHYS
    jne fail
    ; IDT for fatal CPU diagnostics: source error/RIP/CR2 are explicit.
    mov rbx, TABLES_PHYS + 0x8000
    mov rax, fault_gp
    mov edi, 13
    call gate
    mov rax, fault_pf
    mov edi, 14
    call gate
    mov rax, fault_ud
    mov edi, 6
    call gate
    lidt [idtr]
    mov rsi, msg_contract
    call puts
    ; Existing standard GSBASE implementation must preserve a canonical alias.
    mov ecx, 0xc0000101
    mov rax, DMAP_BASE + INFO_PHYS
    mov rdx, rax
    shr rdx, 32
    wrmsr
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov rbx, DMAP_BASE + INFO_PHYS
    cmp rax, rbx
    jne fail
    mov rax, 0x31303042414c3550
    cmp [gs:0], rax
    jne fail
    mov rsi, msg_gs
    call puts
    ; TSC MSR and RDTSC must observe the same real virtual counter.
    mov ecx, 0x10
    xor eax, eax
    xor edx, edx
    wrmsr
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov r8, rax
    mov ecx, 0x10
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov r9, rax
    cmp r9, r8
    jb fail_tsc
    rdtsc
    shl rdx, 32
    or rax, rdx
    cmp rax, r9
    jb fail_tsc
    mov ecx, 0x10
    xor eax, eax
    mov edx, 0x12345678
    wrmsr
    rdmsr
    cmp edx, 0x12345678
    jne fail_tsc
    cmp eax, 0x100000
    ja fail_tsc
    mov rsi, msg_tsc
    call puts
%if FAULT_OP == 1 || FAULT_OP == 2
    mov ecx, 0xdeadbeef
%if FAULT_OP == 1
    rdmsr
%else
    xor eax, eax
    xor edx, edx
    wrmsr
%endif
    jmp fail_expected_gp
%elif FAULT_OP == 3
    ud2
%elif FAULT_OP == 4
.stall: hlt
    jmp .stall
%endif
%if FAULT_OP >= 5
    call test_translation
%endif
    ; Original reported Titania DMAP address, no putc binary patch or syscall.
    mov rbx, DMAP_BASE + 0xc1010100
    mov rsi, msg_uart
.next:
    lodsb
    test al, al
    jz .drain
    movzx edi, al
    mov ecx, 4000000
.poll:
    test dword [rbx + 0xc], 0x800
    jz .write
    loop .poll
    jmp fail
.write:
    mov [rbx + 4], edi
    jmp .next
.drain:
    mov ecx, 4000000
.wait:
    test dword [rbx + 0xc], 0x800
    jz .done
    loop .wait
    jmp fail
.done:
    mov rsi, msg_dmap
    call puts
    mov rsi, msg_pass
    call puts
    mov dx, 0xf4
    mov al, 0x10
    out dx, al
    hlt
    jmp $
%if FAULT_OP >= 5
test_translation:
    mov rbx, 0x100000000
    mov r12, KERNEL_PHYS + page_a - $$
    mov r13, KERNEL_PHYS + page_b - $$
    mov rax, 0x1111222233334444
    mov [r12], rax
    mov rdx, 0x5555666677778888
    mov [r13], rdx
    cmp [rbx], rax
    jne fail_translation
    mov rax, 0x2222333344445555
    mov [rbx], rax
    cmp [r12], rax
    jne fail_translation
    mov rax, r13
    or rax, 0x13
    mov [TABLES_PHYS + 0xa000], rax
%if FAULT_OP != 7
    invlpg [rbx]
%endif
    cmp [rbx], rdx
    jne fail_translation
    mov rax, 0x3333444455556666
    mov [rbx], rax
    cmp [r13], rax
    jne fail_translation
    ; Own six-byte instruction sequence: mov eax,0x5a17; ret.
    mov rax, 0x0000c300005a17b8
    mov [r13], rax
    call rbx
    cmp eax, 0x5a17
    jne fail_translation
    mov rsi, msg_translation
    call puts
%if FAULT_OP == 6
    mov ecx, 0xc0000080
    rdmsr
    or eax, 0x800 ; EFER.NXE
    wrmsr
    mov dword [TABLES_PHYS + 0xa004], 0x80000000
    invlpg [rbx]
    call rbx ; must #PF(P=1, W=0, U=0, I/D=1), CR2=4 GiB alias
    mov rsi, msg_nx_failed
    call puts
    jmp exit_failure
%endif
    ret
fail_translation:
    mov rsi, msg_translation_failed
    call puts
    jmp exit_failure
%endif
gate:
    shl rdi, 4
    add rdi, rbx
    mov word [rdi], ax
    mov word [rdi + 2], 8
    mov byte [rdi + 4], 0
    mov byte [rdi + 5], 0x8e
    shr rax, 16
    mov word [rdi + 6], ax
    shr rax, 16
    mov dword [rdi + 8], eax
    ret
fault_gp:
    mov r12d, 13
    jmp fault
fault_pf:
    mov r12d, 14
    jmp fault
fault_ud:
    push qword 0 ; #UD has no CPU-pushed error code
    mov r12d, 6
fault:
    mov r13, rcx ; preserve MSR index before printing
    mov rsi, msg_fault
    call puts
    mov rax, r12
    call hex
    mov rsi, msg_error
    call puts
    mov rax, [rsp]
    call hex
    mov rsi, msg_rip
    call puts
    mov rax, [rsp + 8]
    call hex
    mov rsi, msg_cr2
    call puts
    mov rax, cr2
    call hex
    mov rsi, msg_msr
    call puts
    mov rax, r13
    call hex
    mov rsi, newline
    call puts
    jmp exit_failure
fail_tsc:
    mov rsi, msg_bad_tsc
    call puts
    jmp exit_failure
fail_expected_gp:
    mov rsi, msg_bad_gp
    call puts
    jmp exit_failure
fail:
    mov rsi, msg_bad
    call puts
exit_failure:
    mov dx, 0xf4
    mov al, 0x11
    out dx, al
    cli
    hlt
    jmp $
puts:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    mov dx, 0x3f8
    out dx, al
    jmp puts
.done: ret
hex:
    mov r10, rax
    mov r11d, 16
.digit:
    rol r10, 4
    mov al, r10b
    and al, 0xf
    cmp al, 10
    jb .decimal
    add al, 'a' - 10
    jmp .emit
.decimal: add al, '0'
.emit:
    mov dx, 0x402
    out dx, al
    mov dx, 0x3f8
    out dx, al
    dec r11d
    jnz .digit
    ret
idtr: dw 4095
    dq TABLES_PHYS + 0x8000
msg_handoff: db 'BOOT:kernel-entry64', 10, 0
msg_contract: db 'BOOT:handoff-validated', 10, 0
msg_gs: db 'BOOT:gsbase-alias-ok', 10, 0
msg_tsc: db 'BOOT:tsc-msr-coherent', 10, 0
msg_uart: db 'BOOT:uart-via-dmap', 10, 0
msg_dmap: db 'BOOT:dmap-mmio-ok', 10, 0
msg_pass: db 'BOOT:PASS synthetic-only', 10, 0
msg_bad: db 'BOOT:FAIL reason=handoff-or-mmio', 10, 0
msg_bad_tsc: db 'BOOT:FAIL reason=tsc-contract', 10, 0
msg_bad_gp: db 'BOOT:FAIL reason=expected-gp-not-raised', 10, 0
msg_translation: db 'BOOT:translation-remap-ok', 10, 0
msg_translation_failed: db 'BOOT:FAIL reason=translation-stale', 10, 0
msg_nx_failed: db 'BOOT:FAIL reason=nx-execution-not-blocked', 10, 0
msg_fault: db 'BOOT:FAULT vector=', 0
msg_error: db ' error=', 0
msg_rip: db ' rip=', 0
msg_cr2: db ' cr2=', 0
msg_msr: db ' rcx=', 0
newline: db 10, 0
align 4096, db 0
page_a: times 4096 db 0
page_b: times 4096 db 0
image_end:
