; SPDX-License-Identifier: MIT
; Authored boot-dependency test. Not a Sony image or emulated OS boot screen.
BITS 64
DEFAULT ABS
%include "layout.inc"
ORG KERNEL_VA
%define BOX 0x60000
times KERNEL_ENTRY-KERNEL_VA db 0
entry:
    nop ; observer single-steps this exact source byte before initialization
    cli
    cld
    mov r15, rdi
    mov edi, BOX
    xor eax, eax
    mov ecx, 4096/8
    rep stosq
    mov rax, 'P10BOOT1'
    mov [BOX], rax
    mov qword [BOX+16], 1
    mov [BOX+24], rsp
    mov rax, cr3
    mov [BOX+32], rax
    mov [BOX+40], r15
    mov rax, 0x31303042414c3550
    cmp [r15], rax
    jne fail
    cmp qword [r15+16], KERNEL_PHYS
    jne fail
    cmp qword [r15+24], image_end-$$
    jne fail
    cmp rsp, STACK_TOP
    jne fail
    ; COM1 is a separate channel from debugcon and physical Titania MMIO.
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
    mov rsi, entry_msg
    call puts
    mov edi, 6
    mov rax, ud_handler
    call gate
    mov edi, 13
    mov rax, gp_handler
    call gate
    mov edi, 14
    mov rax, pf_handler
    call gate
    lidt [idtr]
    xor eax, eax
    cpuid
    mov [BOX+0x200], ebx
    mov [BOX+0x204], edx
    mov [BOX+0x208], ecx
    mov eax, 1
    cpuid
    mov [BOX+0x210], eax
    mov [BOX+0x214], ecx
    mov [BOX+0x218], edx
    mov eax, 0x80000008
    cpuid
    mov [BOX+0x220], eax
    ; Exercise the high KVA, shared physical backing and DMAP, not just prints.
    mov rax, DMAP_BASE+INFO_PHYS
    mov ecx, 0xc0000100
    call wrbase
    mov ecx, 0xc0000101
    call wrbase
    mov rax, DMAP_BASE+INFO_PHYS+8
    mov ecx, 0xc0000102
    call wrbase
    mov rax, 0x31303042414c3550
    cmp [fs:0], rax
    jne fail
    cmp [gs:0], rax
    jne fail
    swapgs
    mov r11, 0x4000000001 ; version=1, length=64
    cmp [gs:0], r11
    jne fail
    swapgs
    mov qword [BOX+16], 2
%if PROBE_MODE == 1
    mov ecx, 0x1dd ; observed historical frontier, not a fabricated implementation
unknown_site:
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [BOX+0x70], rax
    mov qword [BOX+0x68], 1 ; reached only if the unsupported read was accepted
    jmp fail
%endif
    ; Architectural TSC writes must affect both RDMSR and RDTSC.
    mov ecx, 0x10
    xor eax, eax
    mov edx, 0x12345678
tsc_write:
    wrmsr
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [BOX+0x50], rax
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov [BOX+0x58], rax
    shr rax, 32
    cmp eax, 0x12345678
    jne fail
    mov rax, [BOX+0x50]
    shr rax, 32
    cmp eax, 0x12345678
    jne fail
    mov qword [BOX+16], 3
    mov rbx, DMAP_BASE+0xc1010100
uart_site:
    mov eax, [rbx+0xc]
    mov rsi, uart_msg
.next:
    lodsb
    test al, al
    jz .drain
    movzx edi, al
    mov ecx, 1000000
.poll:
    test dword [rbx+0xc], 0x800
    jz .send
    loop .poll
    jmp fail
.send:
    mov [rbx+4], edi
    jmp .next
.drain:
    mov ecx, 1000000
.wait:
    test dword [rbx+0xc], 0x800
    jz .done
    loop .wait
    jmp fail
.done:
    mov qword [BOX+16], 4
    mov qword [BOX+8], 1
    jmp checkpoint
wrbase:
    mov rdx, rax
    shr rdx, 32
    wrmsr
    ret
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
ud_handler:
    push 0
    push 6
    jmp fault
gp_handler:
    push 13
    jmp fault
pf_handler:
    push 14
fault:
    mov rax, [rsp]
    mov [BOX+0x80], rax
    mov rax, [rsp+8]
    mov [BOX+0x88], rax
    mov rax, [rsp+16]
    mov [BOX+0x90], rax
    mov rax, cr2
    mov [BOX+0x98], rax
    mov [BOX+0xa0], rsp
    mov rax, [rsp+24]
    mov [BOX+0xa8], rax
    mov qword [BOX+8], 2
    jmp checkpoint
fail:
    mov qword [BOX+8], 3
checkpoint:
    mov rsi, checkpoint_msg
    call puts
.wait:
    cmp dword [BOX+0xf4], 1
    je .exit
    pause
    jmp .wait
.exit:
    mov al, 0x10
    cmp qword [BOX+8], 1
    je .send
    inc al
.send:
    mov dx, 0xf4
    out dx, al
    hlt
    jmp $
puts:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    push rax
.serial:
    mov dx, 0x3fd
    in al, dx
    test al, 0x20
    jz .serial
    pop rax
    mov dx, 0x3f8
    out dx, al
    jmp puts
.done: ret
idtr: dw 4095
    dq TABLES_PHYS+0x8000
entry_msg: db 'INTEGRATION:original-payload-entry',10,0
checkpoint_msg: db 'INTEGRATION:CHECKPOINT',10,0
uart_msg: db 'INTEGRATION:physical-uart-via-dmap',10,0
align 8
metadata:
    db 'P10META1'
%if PROBE_MODE == 1
    dq unknown_site
%else
    dq 0
%endif
    dq tsc_write, uart_site
align 4096, db 0
times 8192 db 0 ; original loader's alias backing contract
%if TOTAL_BYTES
times TOTAL_BYTES-($-$$) db 0
%endif
image_end:
