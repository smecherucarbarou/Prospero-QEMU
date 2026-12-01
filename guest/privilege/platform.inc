; SPDX-License-Identifier: MIT
; Reused original Phase 8 ACPI, HPET and INIT/SIPI support.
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
    mov byte [rdi+4], 1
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
