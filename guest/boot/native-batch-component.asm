; Authored entry shim for isolated integer-only component validation.
; This is not a Sony boot loader or a complete architectural checkpoint.
BITS 32
ORG 0x100000
header:
    dd 0x1badb002,0x10003,-(0x1badb002+0x10003)
    dd header,header,image_end,image_end,start
    dq ready
start:
    cli
    lgdt [gdtr]
    mov eax,0x20
    mov cr4,eax
    mov eax,0x40000000
    mov cr3,eax
    mov ecx,0xc0000080
    mov eax,0x900
    xor edx,edx
    wrmsr
    mov eax,0x80010033
    mov cr0,eax
    jmp 32:long_mode
BITS 64
long_mode:
    mov ax,40
    mov ss,ax
    mov gs,ax
    mov ax,59
    mov ds,ax
    mov es,ax
    mov ax,19
    mov fs,ax
ready:
    jmp ready
align 8
gdtr: dw gdt_end-gdt-1
    dq gdt
gdt:
    dq 0,0,0x00cff3000000ffff,0
    dq 0x00af9b000000ffff,0x00cf93000000ffff,0,0x00cff3000000ffff
gdt_end:
image_end:
