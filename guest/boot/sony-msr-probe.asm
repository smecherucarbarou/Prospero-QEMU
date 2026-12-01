; SPDX-License-Identifier: MIT
; Authored synthetic-state test, not Sony code or a Sony hardware contract.
bits 64
default abs
%include "layout.inc"
org KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
%define BOX 0x60000
%define IDT 0x65000
%macro SNAP 1
%assign n 0
%rep 9
    mov ecx, 0xc000010f+n
    rdmsr
    mov [BOX+%1+n*8], eax
    mov [BOX+%1+n*8+4], edx
%assign n n+1
%endrep
%endmacro
%macro SETBANK 1
    mov ecx, 0xc000010f
    mov eax, 1
    xor edx, edx
    wrmsr
%assign n 0
%rep 8
    mov ecx, 0xc0000110+n
    mov rax, %1+n
    mov rdx, rax
    shr rdx, 32
    wrmsr
%assign n n+1
%endrep
%endmacro
%macro GATE 3
    mov rax, %2
    mov word [IDT+%1*16], ax
    mov word [IDT+%1*16+2], 8
    mov word [IDT+%1*16+4], %3
    shr rax, 16
    mov word [IDT+%1*16+6], ax
    shr rax, 16
    mov dword [IDT+%1*16+8], eax
    mov dword [IDT+%1*16+12], 0
%endmacro
code_start:
    jmp start
    times 8-($-$$-(KERNEL_ENTRY-KERNEL_VA)) db 0
    dq 0x31524d53594e4f53 ; SONYSMR1 own signature
    dq checkpoint, restored, reset_ready
start:
    cli
    cld
    GATE 13,gp,0x8e00
    GATE 0x80,from_user,0xee00
    lidt [idtr]
    SNAP 0x100
reset_ready:
    cmp dword [BOX+8], 1
    je halt
    mov dword [BOX+8],1
    SETBANK 0xfedcba9800000100
    SNAP 0x180
%if LBR_ENABLED
    mov ecx,0x1d9
    mov eax,1
    xor edx,edx
    wrmsr
    jmp .lbr_branch
.lbr_branch:
%endif
    ; Unsupported control values: preserve the preceding state on every fault.
%assign n 0
%rep 6
    mov ecx,0xc000010f
    mov rax,[bad_values+n*8]
    mov rdx,rax
    shr rdx,32
    wrmsr
%assign n n+1
%endrep
%assign n 0
%rep 4
    mov ecx,[bad_indices+n*4]
    rdmsr
    mov eax,1
    xor edx,edx
    wrmsr
%assign n n+1
%endrep
    ; Nested #GP from an out-of-bank index must still be delivered.
    mov dword [BOX+0x24],1
    mov ecx,0xc0000118
    rdmsr
    ; GDT + TSS permit three real CPL3 MSR accesses in this authored probe.
    lgdt [gdtr]
    mov qword [0x67004],0x69ff0
    mov word [0x67066],104
    mov ax,0x28
    ltr ax
    ; Only this test's user text and stack translation paths gain U/S.
    mov rdi,user
    call user_path
    mov edi,0x6d000
    call user_path
    mov rax,cr3
    mov cr3,rax
    push 0x1b
    push 0x6dff0
    push 2
    push 0x23
    mov rax,user
    push rax
    iretq
user:
    mov ecx,0xc0000110
    rdmsr
    mov eax,1
    xor edx,edx
    wrmsr
    mov ecx,0xc000010f
    wrmsr
    int 0x80
from_user:
    mov rsp,STACK_TOP
    SNAP 0x200
    mov rax,ap_entry
    mov [BOX+48],rax
    mov rsi,ap_blob
    mov edi,0x10000
    mov ecx,ap_blob_end-ap_blob
    rep movsb
    mov r11,0xfee00000
    mov dword [r11+0x310],1<<24
    mov dword [r11+0x300],0xc500
    mov ecx,2000000
.delay: pause
    loop .delay
    mov dword [r11+0x310],1<<24
    mov dword [r11+0x300],0x8500
    mov dword [r11+0x310],1<<24
    mov dword [r11+0x300],0x4610
.ap_wait:
    cmp dword [BOX+16],1
    jne .ap_wait
    SNAP 0x380
checkpoint:
    cmp dword [BOX+20],0
    je checkpoint
    SNAP 0x400
    mov dword [BOX+0x34],1
.ap_restore_wait:
    cmp dword [BOX+0x38],1
    jne .ap_restore_wait
restored:
    hlt
    jmp restored
halt:
    hlt
    jmp halt
gp:
    inc dword [BOX+12]
    test byte [rsp+16],3
    jz .nested
    inc dword [BOX+0x28]
.nested:
    cmp dword [BOX+0x24],1
    jne .recover
    mov dword [BOX+0x24],2
    push rcx
    mov ecx,0xc0000118
    rdmsr
    pop rcx
    inc dword [BOX+0x2c]
.recover:
    ; Recovery is exclusive to this authored test's 2-byte MSR instructions.
    add qword [rsp+8],2
    add rsp,8
    xor eax,eax
    xor edx,edx
    iretq
user_path:
    mov rbx,cr3
    mov r8,0x000ffffffffff000
    mov ecx,39
.level:
    mov rax,rdi
    shr rax,cl
    and eax,511
    lea rdx,[rbx+rax*8]
    or qword [rdx],4
    mov rbx,[rdx]
    test bl,128
    jnz .done
    and rbx,r8
    sub ecx,9
    cmp ecx,12
    jae .level
.done: ret
ap_entry:
    lidt [idtr]
    SNAP 0x280
    SETBANK 0x0123456700000200
    SNAP 0x300
    mov dword [BOX+16],1
.wait:
    cmp dword [BOX+0x34],1
    jne .wait
    SNAP 0x480
    mov dword [BOX+0x38],1
.halt: hlt
    jmp .halt
align 8
idtr: dw 4095
    dq IDT
gdt:
    dq 0,0x00af9a000000ffff,0x00cf92000000ffff
    dq 0x00cff2000000ffff,0x00affa000000ffff
    dq 0x0000890670000067,0 ; 64-bit available TSS at 0x67000
gdtr: dw $-gdt-1
    dq gdt
bad_values: dq 0,2,0x40,0x41,0x100000000,0xffffffffffffffff
bad_indices: dd 0xc000010e,0xc0000118,0xc000011f,0xc0010110
ap_blob: incbin "ap-start.bin"
ap_blob_end:
    times 0x4000-($-code_start) db 0
