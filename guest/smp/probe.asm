; SPDX-License-Identifier: MIT
; Two-CPU architectural test. This is not an operating system or Sony code.
BITS 64
DEFAULT ABS
%include "layout.inc"
%include "protocol.inc"
ORG KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
bsp_entry:
    cli
    cld
    xor eax, eax
    mov edi, BOX
    mov ecx, 0x3000/8
    rep stosq
    mov rax, 0x313030504d533850 ; P8SMP001
    mov [BOX], rax
    mov dword [BOX+20], TEST_MODE
    mov dword [BOX+40], 1
    mov dword [BOX+16], 1
    mov rsi, start_msg
    call puts
    ; Mask legacy PIC and local external/timer sources; use explicit IPIs only.
    mov al, 0xff
    out 0x21, al
    out 0xa1, al
    call apic_enable
    mov eax, [r11+0x20]
    shr eax, 24
    mov [BOX+24], eax
    call discover_ap
    ; Install common gates before the AP can enter the payload.
    mov rax, gp_handler
    mov edi, 13
    call gate
    mov rax, req_handler
    mov edi, REQ_VECTOR
    call gate
    mov rax, ack_handler
    mov edi, ACK_VECTOR
    call gate
    lidt [idtr]
    mov rsi, ap_blob
    mov edi, AP_START
    mov ecx, ap_blob_end-ap_blob
    rep movsb
    mov rax, ap_entry
    mov [BOX+48], rax
    mov rax, 0xb5b5b5b5b5b5b5b5
    mov [BSP_STACK_LOW], rax
    mov rax, 0xa5a5a5a5a5a5a5a5
    mov [AP_STACK_LOW], rax
    mov ebp, CPU0
    mov [rbp+ENTRY_RSP], rsp
    mov dword [rbp+ROLE], 0
    call init_cpu
    mov dword [rbp+ONLINE], 1
    mov dword [BOX+16], 2
    call start_ap
    mov eax, 500000
    call deadline
.online:
    cmp dword [BOX+8], 3
    je finish_failure
    cmp dword [CPU1+ONLINE], 1
    je .online_ok
    mov rax, [r9+0xf0]
    cmp rax, r10
    jae fail_startup
    pause
    jmp .online
.online_ok:
    mov dword [BOX+16], 3
    sti
    mov r14d, 1
.round:
    ; Change only BSP GS_BASE and BSP data while AP retains its own bases.
    lea rax, [rbp+GS_ALT]
    test r14d, 1
    jnz .chosen
    lea rax, [rbp+GS_MARK]
.chosen:
    mov [rbp+GS_EXPECT], rax
    mov ecx, 0xc0000101
    call write_msr
    mov rax, 0x6500000000000000
    xor rax, r14
    mov [gs:0], rax
    mov [BOX+68], r14d
    mfence
    mov edi, [BOX+28]
%if TEST_MODE == 2
    mov edi, [BOX+24] ; Deliberately misdirect request to the BSP.
%endif
    mov eax, REQ_VECTOR
    call send_ipi
    mov eax, 300000
    call deadline
.wait_reply:
    cmp dword [BOX+8], 3
    je finish_failure
    cmp [BOX+80], r14d
    je .replied
    mov rax, [r9+0xf0]
    cmp rax, r10
    jae fail_order
    pause
    jmp .wait_reply
.replied:
    call verify_bases
    call verify_registers
    inc r14d
    cmp r14d, ROUNDS+1
    jne .round
    cli
    cmp dword [CPU0+IPI_COUNT], ROUNDS
    jne fail_order
    cmp dword [CPU1+IPI_COUNT], ROUNDS
    jne fail_order
    mov dword [BOX+16], 4
    mov dword [BOX+8], 1 ; Preserve all core state until host readback/ACK.
    mov rsi, core_msg
    call puts
.core_ack:
    cmp dword [CORE_ACK], 1
    je .core_read
    pause
    jmp .core_ack
.core_read:
%if CHECK_TSC_INIT
    ; AP writes a distinguishable per-vCPU TSC; INIT must preserve it.
    mov dword [BOX+40], 2
    mov dword [CPU1+ONLINE], 0
    mov dword [BOX+16], 5
    call start_ap
    mov eax, 500000
    call deadline
.restarted:
    cmp dword [CPU1+ONLINE], 2
    je .restart_ok
    mov rax, [r9+0xf0]
    cmp rax, r10
    jae fail_startup
    pause
    jmp .restarted
.restart_ok:
    mov rax, [CPU1+TSC_AFTER]
    mov rdx, rax
    shr rdx, 32
    cmp edx, 0x12345678
    jne fail_tsc
    cmp rax, [CPU1+TSC_BEFORE]
    jb fail_tsc
    mov rax, [CPU1+TSC_MSR_AFTER]
    cmp rax, [CPU1+TSC_AFTER]
    jb fail_tsc
    shr rax, 32
    cmp eax, 0x12345678
    jne fail_tsc
    rdtsc
    cmp edx, 0x22334455
    jne fail_tsc
%endif
    mov dword [BOX+16], 6
    mov dword [BOX+8], 2
    mov rsi, pass_msg
    call puts
    jmp wait_final
ap_entry:
    cli
    cld
    mov ebp, CPU1
    lock inc dword [BOX+36]
    cmp dword [BOX+40], 2
    je .restart
    mov dword [rbp+ROLE], 1
    mov [rbp+ENTRY_RSP], rsp
    lidt [idtr]
    call apic_enable
    call init_cpu
    mfence
    mov dword [rbp+ONLINE], 1
    sti
.park:
    cmp dword [BOX+8], 3
    je .halt
    pause
    jmp .park
.restart:
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov [rbp+TSC_AFTER], rax
    mov ecx, 0x10
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbp+TSC_MSR_AFTER], rax
    mfence
    mov dword [rbp+ONLINE], 2
.halt:
    cli
    hlt
    jmp .halt

init_cpu:
    mov eax, [r11+0x20]
    shr eax, 24
    mov [rbp+APIC_ID], eax
    mov eax, 1
    cpuid
    shr ebx, 24
    mov [rbp+CPUID_ID], ebx
    cmp ebx, [rbp+APIC_ID]
    jne fail_isolation
    mov eax, [rbp+ROLE]
    mov eax, [BOX+24+rax*4]
    cmp eax, [rbp+APIC_ID]
    jne fail_isolation
    mov eax, [rbp+ROLE]
    shl eax, 4
    mov [r11+0x80], eax
    mov eax, [r11+0x80]
    mov [rbp+TPR_VALUE], eax
    lea rax, [rbp+FS_MARK]
    mov [rbp+FS_EXPECT], rax
    mov ecx, 0xc0000100
    call write_msr
    lea rax, [rbp+GS_MARK]
%if TEST_MODE == 3
    cmp dword [rbp+ROLE], 1
    jne .not_shared
    mov eax, CPU0+GS_MARK
.not_shared:
%endif
    mov [rbp+GS_EXPECT], rax
    mov ecx, 0xc0000101
    call write_msr
    lea rax, [rbp+KGS_MARK]
    mov [rbp+KGS_EXPECT], rax
    mov ecx, 0xc0000102
    call write_msr
    mov eax, [rbp+ROLE]
    mov rdx, 0xf500000000000000
    or rdx, rax
    mov [rbp+FS_MARK], rdx
    mov rdx, 0x6500000000000000
    or rdx, rax
    mov [rbp+GS_MARK], rdx
    mov [rbp+GS_ALT], rdx
    mov rdx, 0x6b00000000000000
    or rdx, rax
    mov [rbp+KGS_MARK], rdx
    mov rax, [fs:0]
    cmp rax, [rbp+FS_MARK]
    jne fail_isolation
    mov rax, [gs:0]
    cmp rax, [rbp+GS_MARK]
    jne fail_isolation
    call verify_bases
    ; Each CPU independently recovers three invalid writes, preserving all bases.
    mov r15d, 0xc0000100
.invalid:
    mov dword [rbp+GP_ACTIVE], 1
    mov rax, 0x0000800000000000
    mov ecx, r15d
.wrmsr:
    call invalid_write
    mov dword [rbp+GP_ACTIVE], 0
    call verify_bases
    inc r15d
    cmp r15d, 0xc0000103
    jne .invalid
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov [rbp+TSC_INITIAL], rax
    mov ecx, 0x10
    xor eax, eax
    mov edx, 0x22334455
    cmp dword [rbp+ROLE], 0
    je .tsc_set
    mov edx, 0x12345678
.tsc_set:
    wrmsr
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov [rbp+TSC_BEFORE], rax
    mov r12, 0x1212121212121200
    mov r13, 0x1313131313131300
    or r12, rbp
    or r13, rbp
    mov dword [rbp+FLAGS], 1
    ret
invalid_write:
    mov rdx, rax
    shr rdx, 32
.site:
    wrmsr
    ret
write_msr:
    mov rdx, rax
    shr rdx, 32
    wrmsr
    ret
verify_bases:
    mov ecx, 0xc0000100
    rdmsr
    shl rdx, 32
    or rax, rdx
    cmp rax, [rbp+FS_EXPECT]
    jne fail_isolation
    mov ecx, 0xc0000101
    rdmsr
    shl rdx, 32
    or rax, rdx
    cmp rax, [rbp+GS_EXPECT]
    jne fail_isolation
    mov ecx, 0xc0000102
    rdmsr
    shl rdx, 32
    or rax, rdx
    cmp rax, [rbp+KGS_EXPECT]
    jne fail_isolation
    ret
verify_registers:
    mov rax, 0x1212121212121200
    or rax, rbp
    cmp rax, r12
    jne fail_isolation
    mov rax, 0x1313131313131300
    or rax, rbp
    cmp rax, r13
    jne fail_isolation
    ret

req_handler:
    push qword REQ_VECTOR
    jmp ipi_handler
ack_handler:
    push qword ACK_VECTOR
ipi_handler:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    mov [rbp+IRQ_RSP], rsp
    mov ebx, [rsp+80]
    mov eax, [rbp+ROLE]
    test eax, eax
    jz .bsp_vector
    cmp ebx, REQ_VECTOR
    jne fail_target
    jmp .target_ok
.bsp_vector:
    cmp ebx, ACK_VECTOR
    jne fail_target
    mov eax, [BOX+76]
    cmp eax, [BOX+68]
    jne fail_order
.target_ok:
    call verify_registers
    call verify_bases
    mov ecx, 0xc0000100
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbp+IRQ_FS], rax
    ; Simulated kernel entry at CPL0: SWAPGS selects this CPU's kernel marker.
    swapgs
    mov rax, [gs:0]
    cmp rax, [rbp+KGS_MARK]
    jne fail_isolation
    mov ecx, 0xc0000101
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbp+IRQ_GS], rax
    mov ecx, 0xc0000102
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbp+IRQ_KGS], rax
    swapgs
    call verify_bases
    mov eax, [r11+0x120]
    mov [rbp+ISR_SEEN], eax
    mov ecx, ebx
    sub ecx, 64
    bt eax, ecx
    jnc fail_eoi
%if TEST_MODE == 4
    cmp dword [rbp+ROLE], 1
    je .skip_eoi
%endif
    mov dword [r11+0xb0], 0
    inc dword [rbp+EOI_COUNT]
.skip_eoi:
    mov eax, [r11+0x120]
    mov [rbp+ISR_AFTER], eax
    bt eax, ecx
    jc fail_eoi
    inc dword [rbp+IPI_COUNT]
    mov eax, [rbp+IPI_COUNT]
    cmp eax, [BOX+68]
    jne fail_order
    mfence
    cmp dword [rbp+ROLE], 0
    je .ack_done
    mov [BOX+76], eax
    mov edi, [BOX+24]
    mov eax, ACK_VECTOR
    call send_ipi
    jmp .restore
.ack_done:
    mov [BOX+80], eax
.restore:
    or dword [rbp+FLAGS], 2
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 8
    iretq
gp_handler:
    cmp dword [rbp+GP_ACTIVE], 1
    jne fail_gp
    cmp qword [rsp], 0
    jne fail_gp
    push rax
    mov rax, [rsp+16]
    mov [rbp+GP_RIP], rax
    cmp rax, invalid_write.site
    jne fail_gp
    inc dword [rbp+GP_COUNT]
    add qword [rsp+16], 2
    pop rax
    add rsp, 8
    iretq

apic_enable:
    mov r11d, LAPIC
    mov ecx, 0x1b
    rdmsr
    or eax, 0x800
    wrmsr
    mov dword [r11+0xf0], 0x1ff
    mov dword [r11+0x80], 0
    mov dword [r11+0x320], 0x10000
    mov dword [r11+0x350], 0x10000
    mov dword [r11+0x360], 0x10000
    ret
send_ipi:
    shl edi, 24
    mov [r11+0x310], edi
    mov [r11+0x300], eax
.delivered:
    test dword [r11+0x300], 0x1000
    jnz .delivered
    ret
start_ap:
    mov edi, [BOX+28]
    mov eax, 0xc500
    call send_ipi
    inc dword [BOX+44]
    mov eax, 10000
    call delay_us
    mov edi, [BOX+28]
    mov eax, 0x8500
    call send_ipi
%if TEST_MODE != 1
    mov edi, [BOX+28]
    mov eax, 0x4610
    call send_ipi
    mov eax, 200
    call delay_us
    mov edi, [BOX+28]
    mov eax, 0x4610
    call send_ipi
%endif
    ret
deadline:
    ; HPET period is femtoseconds; convert requested microseconds to ticks.
    mov ecx, 1000000000
    mul rcx
    div qword [BOX+128]
    add rax, [r9+0xf0]
    mov r10, rax
    ret
delay_us:
    call deadline
.wait:
    mov rax, [r9+0xf0]
    cmp rax, r10
    jae .done
    pause
    jmp .wait
.done: ret
gate:
    shl rdi, 4
    add rdi, TABLES_PHYS+0x8000
    mov [rdi], ax
    mov word [rdi+2], 8
    mov byte [rdi+4], 0
    mov byte [rdi+5], 0x8e
    shr rax, 16
    mov [rdi+6], ax
    shr rax, 16
    mov [rdi+8], eax
    ret

discover_ap:
    movzx esi, word [0x40e]
    shl esi, 4
    lea ebx, [rsi+1024]
    call scan_rsdp
    test rsi, rsi
    jnz .rsdp
    mov esi, 0xe0000
    mov ebx, 0x100000
    call scan_rsdp
    test rsi, rsi
    jz fail_acpi
.rsdp:
    mov [BOX+96], rsi
    mov esi, [rsi+16]
    cmp dword [rsi], 'RSDT'
    jne fail_acpi
    call table_checksum
    mov r8d, [rsi+4]
    add r8, rsi
    lea r9, [rsi+36]
.rsdt:
    cmp r9, r8
    jae fail_acpi
    mov esi, [r9]
    cmp dword [rsi], 'APIC'
    je .madt
    add r9, 4
    jmp .rsdt
.madt:
    mov [BOX+104], rsi
    call table_checksum
    cmp dword [rsi+36], LAPIC
    jne fail_acpi
    mov r8d, [rsi+4]
    add r8, rsi
    add rsi, 44
.entry:
    cmp rsi, r8
    jae .done
    movzx edx, byte [rsi+1]
    cmp edx, 2
    jb fail_acpi
    lea rax, [rsi+rdx]
    cmp rax, r8
    ja fail_acpi
    cmp byte [rsi], 0
    jne .next
    cmp edx, 8
    jb fail_acpi
    test dword [rsi+4], 1
    jz .next
    inc dword [BOX+32]
    movzx eax, byte [rsi+3]
    cmp eax, [BOX+24]
    je .next
    mov [BOX+28], eax
.next:
    add rsi, rdx
    jmp .entry
.done:
    cmp dword [BOX+32], 2
    jne fail_acpi
    mov r9d, HPET
    mov rax, [r9]
    shr rax, 32
    test rax, rax
    jz fail_acpi
    mov [BOX+128], rax
    mov qword [r9+0x10], 1
    ret
scan_rsdp:
    mov rax, 0x2052545020445352
.scan:
    cmp esi, ebx
    jae .missing
    cmp [rsi], rax
    jne .next
    push rax
    mov ecx, 20
    call checksum
    test al, al
    pop rax
    jz .found
.next:
    add esi, 16
    jmp .scan
.missing:
    xor esi, esi
.found: ret
table_checksum:
    cmp rsi, 0x100000
    jb fail_acpi
    mov ecx, [rsi+4]
    cmp ecx, 36
    jb fail_acpi
    cmp ecx, 65536
    ja fail_acpi
    lea rax, [rsi+rcx]
    cmp rax, RAM_MIB*0x100000
    ja fail_acpi
    call checksum
    test al, al
    jnz fail_acpi
    ret
checksum:
    push rsi
    xor eax, eax
.byte:
    add al, [rsi]
    inc rsi
    loop .byte
    pop rsi
    ret

fail_startup: mov edx, 1
    mov r8, fail_startup
    jmp fail
fail_isolation: mov edx, 2
    mov r8, fail_isolation
    jmp fail
fail_target: mov edx, 3
    mov r8, fail_target
    jmp fail
fail_eoi: mov edx, 4
    mov r8, fail_eoi
    jmp fail
fail_order: mov edx, 5
    mov r8, fail_order
    jmp fail
fail_gp: mov edx, 6
    mov r8, fail_gp
    jmp fail
fail_acpi: mov edx, 7
    mov r8, fail_acpi
    jmp fail
fail_tsc: mov edx, 8
    mov r8, fail_tsc
fail:
    xor eax, eax
    lock cmpxchg [BOX+12], edx
    jnz .already_reported
    mov [BOX+144], ebp
    mov [BOX+152], r8
    mfence
    mov dword [BOX+8], 3
.already_reported:
    cmp dword [BOX+8], 3
    jne .already_reported
    cmp ebp, CPU1
    je ap_entry.halt
finish_failure:
    cli
    mov rsi, fail_msg
    call puts
    mov eax, [BOX+12]
    call hex
    mov rsi, newline
    call puts
wait_final:
    cmp dword [FINAL_ACK], 1
    je .exit
    pause
    jmp wait_final
.exit:
    mov dx, 0xf4
    mov al, 0x10
    cmp dword [BOX+8], 2
    je .code
    mov al, 0x11
.code:
    out dx, al
    hlt
    jmp $
puts:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    jmp puts
.done: ret
hex:
    mov r11, rax
    mov ecx, 16
.digit:
    rol r11, 4
    mov al, r11b
    and al, 15
    add al, '0'
    cmp al, '9'
    jbe .emit
    add al, 39
.emit:
    mov dx, 0x402
    out dx, al
    loop .digit
    ret
idtr: dw 4095
    dq TABLES_PHYS+0x8000
start_msg: db 'SMP:entry64 independent guest',10,0
core_msg: db 'SMP:CORE two CPUs, isolated state, IPI and EOI complete',10,0
pass_msg: db 'SMP:PASS',10,0
fail_msg: db 'SMP:FAIL code=',0
newline: db 10,0
ap_blob: incbin "ap-start.bin"
ap_blob_end:
align 4096, db 0
page_a: times 4096 db 0
page_b: times 4096 db 0
