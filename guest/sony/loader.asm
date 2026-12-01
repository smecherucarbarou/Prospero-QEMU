; SPDX-License-Identifier: MIT
; Original nonpatching capture-entry loader. Incomplete experimental handoff.
BITS 32
DEFAULT ABS
%include "layout.inc"
ORG LOADER_PHYS
header:
    dd 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
    dd header, header, image_end, image_end, start
start:
    cli
    cld
    mov esp, STACK_TOP
    cmp eax, 0x2badb002
    jne bad_module
    mov [mbi], ebx
    mov esi, msg_loader
    call puts
    test dword [ebx], 8
    jz bad_module
    cmp dword [ebx + 20], 1
    jne bad_module
    mov edx, [ebx + 24]
    mov esi, [edx]
    mov ecx, [edx + 4]
    sub ecx, esi
    jc bad_module
    cmp ecx, KERNEL_BYTES
    jne bad_module
    mov edi, KERNEL_PHYS
    cmp edi, esi
    jbe .copy_forward
    lea eax, [esi + ecx]
    cmp edi, eax
    jae .copy_forward
    lea esi, [esi + ecx - 1]
    lea edi, [edi + ecx - 1]
    std
    rep movsb
    cld
    jmp .copied
.copy_forward:
    rep movsb
.copied:
    mov esi, msg_copy
    call puts
    ; Identity and DMAP use the same four 2 MiB page directories.
    xor eax, eax
    mov edi, TABLES_PHYS
    mov ecx, 0xb000 / 4
    rep stosd
    mov dword [TABLES_PHYS], (TABLES_PHYS + 0x1000) | 3
    mov dword [TABLES_PHYS + 511 * 8], (TABLES_PHYS + 0x2000) | 3
    mov dword [TABLES_PHYS + DMAP_PML4 * 8], (TABLES_PHYS + 0x3000) | 3
    mov dword [TABLES_PHYS + 0x2000 + 510 * 8], (TABLES_PHYS + 0x4000) | 3
    mov edi, TABLES_PHYS + 0x1000
    mov eax, (TABLES_PHYS + 0x4000) | 3
    mov ecx, 4
.identity:
    mov [edi], eax
    add edi, 8
    add eax, 0x1000
    loop .identity
    mov edi, TABLES_PHYS + 0x3000 + DMAP_PDPT * 8
    mov eax, (TABLES_PHYS + 0x4000) | 3
    mov ecx, DMAP_GIB
.direct:
    mov [edi], eax
    add edi, 8
    add eax, 0x1000
    loop .direct
    mov edi, TABLES_PHYS + 0x4000
    mov eax, 0x93 ; present, writable, large, cache-disabled laboratory pages
    mov ecx, 2048
.pages:
%if UART_READONLY
    mov edx, eax
    and edx, 0xffe00000
    cmp edx, 0xc1000000
    jne .normal_page
    and eax, ~2
.normal_page:
%endif
    mov [edi], eax
    add edi, 8
    add eax, 0x200000
    or eax, 2
    loop .pages
    ; Independently authored 4 KiB alias at VA 4 GiB. Backing consists of
    ; the payload's final two pages, avoiding unowned RAM or firmware ranges.
    mov dword [TABLES_PHYS + 0x1000 + 4 * 8], (TABLES_PHYS + 0x9000) | 3
    mov dword [TABLES_PHYS + 0x9000], (TABLES_PHYS + 0xa000) | 3
    mov dword [TABLES_PHYS + 0xa000], (KERNEL_PHYS + KERNEL_BYTES - 0x2000) | 0x13
    ; Explicit laboratory handoff. This is not Sony's loader ABI.
    mov edi, INFO_PHYS
    mov ecx, 64 / 4
    xor eax, eax
    rep stosd
    mov dword [INFO_PHYS], 'P5LA'
    mov dword [INFO_PHYS + 4], 'B001'
    mov dword [INFO_PHYS + 8], 1
    mov dword [INFO_PHYS + 12], 64
    mov dword [INFO_PHYS + 16], KERNEL_PHYS
    mov dword [INFO_PHYS + 24], KERNEL_BYTES
    mov dword [INFO_PHYS + 32], DMAP_BASE & 0xffffffff
    mov dword [INFO_PHYS + 36], DMAP_BASE >> 32
    mov dword [INFO_PHYS + 40], (DMAP_GIB * 0x40000000) & 0xffffffff
    mov dword [INFO_PHYS + 44], (DMAP_GIB * 0x40000000) >> 32
    mov dword [INFO_PHYS + 48], RAM_MIB * 0x100000
    mov eax, [mbi]
    mov [INFO_PHYS + 56], eax
    mov esi, msg_tables
    call puts
    lgdt [gdtr]
    mov eax, cr4
    or eax, 0x20
    mov cr4, eax
    mov eax, TABLES_PHYS
    mov cr3, eax
    mov ecx, 0xc0000080
    rdmsr
    or eax, 0x100
    wrmsr
    mov eax, cr0
    or eax, 0x80010000 ; PG and supervisor write protection
    mov cr0, eax
    jmp 8:long_mode
bad_module:
    mov esi, msg_bad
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
    jmp puts
.done: ret
BITS 64
long_mode:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, STACK_TOP
    ; Experimental capture entry only: no kernel patches, fake pcpu, security
    ; substitutions or invented services. Unknown handoff fields stay zero.
    mov dword [STACK_TOP], 0
    mov dword [STACK_TOP+4], MODULEP_PHYS >> 12
    mov dword [STACK_TOP+8], (MODULEP_PHYS+4096) >> 12
    xor eax, eax
    mov edi, MODULEP_PHYS
    mov ecx, 4096/8
    rep stosq
    mov edi, 0x9b000
    mov ecx, 4096/8
    rep stosq
    mov rax, KERNEL_ENTRY
    jmp rax
align 8
gdt: dq 0, 0x00af9a000000ffff, 0x00cf92000000ffff
gdtr: dw 23
    dd gdt
mbi: dd 0
msg_loader: db 'BOOT:loader32', 10, 0
msg_copy: db 'BOOT:module-relocated', 10, 0
msg_tables: db 'BOOT:page-tables-ready', 10, 0
msg_bad: db 'BOOT:FAIL reason=module-contract', 10, 0
image_end:
