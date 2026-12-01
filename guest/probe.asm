; SPDX-License-Identifier: MIT
; Our synthetic guest. No Sony code or data. Multiboot a.out-kludge image.
BITS 32
DEFAULT ABS
ORG 0x100000
%ifndef TITANIA
%define TITANIA 0
%endif
%ifndef IOAPIC_TEST
%define IOAPIC_TEST 0
%endif
%define UART 0xc1010100
%define LAPIC 0xfee00000
%define HPET 0xfed00000
header:
    dd 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
    dd header, header, image_end, image_end, start
start:
    cli
    cld
    mov esp, 0x90000
    cmp eax, 0x2badb002
    jne fail32
    ; COM1, 115200 8N1. Independent of debugcon and Titania.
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
    mov esi, msg32
    call puts32
    xor eax, eax
    cpuid
    mov [vendor_text], ebx
    mov [vendor_text + 4], edx
    mov [vendor_text + 8], ecx
    mov esi, msgvendor
    call puts32
    mov esi, vendor_text
    call puts32
    mov eax, 1
    cpuid
    push ecx
    push edx
    mov esi, msgcpuid1
    call puts32
    call hex32
    mov esi, newline
    call puts32
    pop eax
    mov esi, msgfeatures_edx
    call puts32
    call hex32
    mov esi, newline
    call puts32
    pop eax
    mov esi, msgfeatures_ecx
    call puts32
    call hex32
    mov esi, newline
    call puts32
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb fail32
    mov eax, 0x80000001
    cpuid
    test edx, 1 << 29
    jz fail32
    ; Identity-map 4 GiB, including device space. 2 MiB pages, uncached.
    xor eax, eax
    mov edi, 0x70000
    mov ecx, 0x6000 / 4
    rep stosd
    mov dword [0x70000], 0x71003
    mov edi, 0x71000
    mov eax, 0x72003
    mov ecx, 4
.pdpt:
    stosd
    add edi, 4
    add eax, 0x1000
    loop .pdpt
    mov edi, 0x72000
    mov eax, 0x93
    mov ecx, 2048
.pd:
    stosd
    add edi, 4
    add eax, 0x200000
    loop .pd
    lgdt [gdtr]
    mov eax, cr4
    or eax, 1 << 5
    mov cr4, eax
    mov eax, 0x70000
    mov cr3, eax
    mov ecx, 0xc0000080
    rdmsr
    or eax, 1 << 8
    wrmsr
    mov eax, cr0
    or eax, 1 << 31
    mov cr0, eax
    jmp 8:long_entry
fail32:
    mov esi, msgfail32
    call puts32
    mov dx, 0xf4
    mov al, 0x11
    out dx, al
    cli
    hlt
    jmp $
puts32:
    push eax
.loop:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    mov dx, 0x3f8
    out dx, al
    jmp .loop
.done:
    pop eax
    ret
hex32:
    pushad
    mov ebx, eax
    mov ecx, 8
.digit:
    rol ebx, 4
    mov al, bl
    and al, 0xf
    cmp al, 10
    jb .decimal
    add al, 'a' - 10
    jmp .emit
.decimal:
    add al, '0'
.emit:
    mov dx, 0x402
    out dx, al
    mov dx, 0x3f8
    out dx, al
    loop .digit
    popad
    ret
align 8
gdt:
    dq 0, 0x00af9a000000ffff, 0x00cf92000000ffff
gdtr:
    dw 23
    dd gdt
BITS 64
long_entry:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, 0x90000
    mov rsi, msg64
    call puts
    mov rax, 0x123456789abcdef0
    mov [0x200000], rax
    cmp [0x200000], rax
    jne fail64
    mov rsi, msgram
    call puts
    ; LAPIC exists, enabled by hardware; do not silently assume it.
    mov ecx, 0x1b
    rdmsr
    test eax, 1 << 11
    jz fail64
    and eax, 0xfffff000
    cmp eax, LAPIC
    jne fail64
    mov ebx, LAPIC
    mov eax, [rbx + 0x30]
    and eax, 0xff
    cmp eax, 0x10
    jb fail64
    mov rsi, msgapic
    call puts
    ; Standard IOAPIC indirect version register.
    mov ebx, 0xfec00000
    mov dword [rbx], 1
    mov eax, [rbx + 0x10]
    and eax, 0xff
    cmp eax, 0x11
    je .ioapic_ok
    cmp eax, 0x20 ; QEMU also supports the IOAPIC with explicit EOI.
    jne fail64
.ioapic_ok:
    mov rsi, msgioapic
    call puts
    ; HPET existence and a genuinely advancing counter.
    mov ebx, HPET
    mov eax, [rbx]
    cmp eax, -1
    je fail64
    mov dword [rbx + 0x10], 1
    mov rax, [rbx + 0xf0]
    mov ecx, 100000
.hpet_wait:
    cmp [rbx + 0xf0], rax
    jne .hpet_ok
    loop .hpet_wait
    jmp fail64
.hpet_ok:
    mov rsi, msghpet
    call puts
    ; Install one real timer interrupt handler; mask legacy PIC.
    mov al, 0xff
    out 0x21, al
    out 0xa1, al
    mov rdi, idt + 0x40 * 16
    mov rax, timer_isr
    mov word [rdi], ax
    mov word [rdi + 2], 8
    mov byte [rdi + 4], 0
    mov byte [rdi + 5], 0x8e
    shr rax, 16
    mov word [rdi + 6], ax
    shr rax, 16
    mov dword [rdi + 8], eax
    lidt [idtr]
    mov ebx, LAPIC
    mov dword [rbx + 0xf0], 0x1ff
    mov dword [rbx + 0x3e0], 3 ; timer divisor 16
    mov dword [rbx + 0x320], 0x40
    mov dword [rbx + 0x380], 10000
    mov ecx, 4000000
    sti
.irq_wait:
    cmp dword [irq_count], 1
    je .irq_ok
    loop .irq_wait
    cli
    jmp fail64
.irq_ok:
    cli
    mov rsi, msgirq
    call puts
%if IOAPIC_TEST
    ; Synthetic lab peripheral; its registers are not a PS5 specification.
    mov ebx, 0xfedc0000
    cmp dword [rbx], 0x4c414249
    jne fail64
    mov rdi, idt + 0x41 * 16
    mov rax, ioapic_isr
    mov word [rdi], ax
    mov word [rdi + 2], 8
    mov byte [rdi + 4], 0
    mov byte [rdi + 5], 0x8e
    shr rax, 16
    mov word [rdi + 6], ax
    shr rax, 16
    mov dword [rdi + 8], eax
    mov ebx, LAPIC
    mov eax, [rbx + 0x20] ; APIC ID in bits 31:24, used as physical dest
    mov ebx, 0xfec00000
    mov dword [rbx], 0x25 ; GSI 10 redirection high
    mov [rbx + 0x10], eax
    mov dword [rbx], 0x24
    mov dword [rbx + 0x10], 0x18041 ; mask + level trigger + vector 0x41
    mov ebx, 0xfedc0000
    mov dword [rbx + 8], 50 ; artificial 50 us deadline
    mov dword [rbx + 12], 3 ; arm and enable source interrupt
    sti
    mov ecx, 4000000
.pending_wait:
    test dword [rbx + 4], 1
    jnz .pending_ready
    loop .pending_wait
    cli
    jmp fail64
.pending_ready:
    cmp dword [ioirq_count], 0
    jne fail64
    mov rsi, msgmasked
    call puts
    mov ebx, 0xfec00000
    mov dword [rbx], 0x24
    mov dword [rbx + 0x10], 0x8041 ; unmask pending level
    mov ecx, 4000000
.first_ioirq:
    cmp dword [ioirq_count], 1
    je .first_ok
    loop .first_ioirq
    cli
    jmp fail64
.first_ok:
    cli
    mov ebx, 0xfedc0000
    cmp dword [rbx + 4], 0
    jne fail64
    mov rsi, msgioirq
    call puts
    ; A second assertion must arrive after source ACK and LAPIC EOI.
    mov dword [rbx + 12], 3
    mov ecx, 4000000
    sti
.second_ioirq:
    cmp dword [ioirq_count], 2
    je .second_ok
    loop .second_ioirq
    cli
    jmp fail64
.second_ok:
    cli
    mov ebx, 0xfedc0000
    cmp dword [rbx + 16], 2
    jne fail64
    cmp dword [rbx + 4], 0
    jne fail64
    mov ebx, 0xfec00000
    mov dword [rbx], 0x24
    test dword [rbx + 0x10], 1 << 14 ; remote IRR must clear on EOI
    jnz fail64
    mov rsi, msgeoi
    call puts
%endif
%if TITANIA
    mov rsi, msgtitania
.tx:
    lodsb
    test al, al
    jz .tx_done
    movzx edi, al
    mov ebx, UART
    mov ecx, 4000000
.poll:
    test dword [rbx + 0xc], 0x800 ; busy, NOT a ready-high bit
    jz .write
    loop .poll
    jmp fail64
.write:
    mov [rbx + 4], edi
    ; Lab model must expose pending TX before its 1,000 ns deadline.
    ; This also distinguishes absent MMIO returning zero from an idle UART.
    test dword [rbx + 0xc], 0x800
    jz fail64
    jmp .tx
.tx_done:
    mov ecx, 4000000
.drain:
    test dword [rbx + 0xc], 0x800
    jz .drained
    loop .drain
    jmp fail64
.drained:
    mov rsi, msgtitania
    call puts
%endif
    mov rsi, msgpass
    call puts
    mov dx, 0xf4
    mov al, 0x10
    out dx, al
    hlt
    jmp $
fail64:
    mov rsi, msgfail64
    call puts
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
.done:
    ret
timer_isr:
    push rax
    push rbx
    inc dword [irq_count]
    mov ebx, LAPIC
    mov dword [rbx + 0xb0], 0
    pop rbx
    pop rax
    iretq
%if IOAPIC_TEST
ioapic_isr:
    push rax
    push rbx
    inc dword [ioirq_count]
    mov ebx, 0xfedc0000
    mov dword [rbx + 4], 1 ; W1C source before LAPIC EOI
    mov ebx, LAPIC
    mov dword [rbx + 0xb0], 0
    pop rbx
    pop rax
    iretq
%endif
align 8
irq_count: dd 0
ioirq_count: dd 0
idtr:
    dw 4095
    dq idt
msg32: db 'LAB:multiboot32', 10, 0
msgvendor: db 'LAB:cpuid-vendor=', 0
vendor_text: times 12 db 0
    db 10, 0
msgcpuid1: db 'LAB:cpuid-leaf1-eax=', 0
msgfeatures_edx: db 'LAB:cpuid-leaf1-edx=', 0
msgfeatures_ecx: db 'LAB:cpuid-leaf1-ecx=', 0
newline: db 10, 0
msg64: db 'LAB:long-mode64', 10, 0
msgram: db 'LAB:ram-ok', 10, 0
msgapic: db 'LAB:lapic-mmio-ok', 10, 0
msgioapic: db 'LAB:ioapic-mmio-ok', 10, 0
msghpet: db 'LAB:hpet-advancing', 10, 0
msgirq: db 'LAB:lapic-irq-delivered', 10, 0
msgmasked: db 'LAB:ioapic-mask-pending-ok', 10, 0
msgioirq: db 'LAB:ioapic-level-irq-delivered', 10, 0
msgeoi: db 'LAB:ioapic-eoi-rearm-ok', 10, 0
msgtitania: db 'LAB:titania-mmio-ok', 10, 0
msgpass: db 'LAB:PASS', 10, 0
msgfail32: db 'LAB:FAIL:32', 10, 0
msgfail64: db 'LAB:FAIL:64', 10, 0
align 16
idt: times 4096 db 0
image_end:
