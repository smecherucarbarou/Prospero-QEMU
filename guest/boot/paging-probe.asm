; SPDX-License-Identifier: MIT
; Independently authored x86-64 paging fixture. No Sony image/data loaded.
BITS 32
DEFAULT ABS
ORG 0x100000
header:
    dd 0x1badb002,0x10003,-(0x1badb002+0x10003)
    dd header,header,image_end,image_end,start
    dq 0x3130474e49474150 ; PAGING01
    dq checkpoint,complete
    dd 11
start:
    cli
    cld
    mov esp,0x70000
    lgdt [gdtr]
    xor eax,eax
    mov edi,0x200000
    mov ecx,0x6000/4
    rep stosd
    mov dword [0x200000],0x201003
    mov dword [0x201000],0x202003
    mov edi,0x202000
    mov eax,0x83
    mov ecx,4
.identity:
    mov [edi],eax
    add edi,8
    add eax,0x200000
    loop .identity
    mov dword [0x200800],0x203003
    mov dword [0x203000],0x204003
    mov dword [0x204000],0x205003
    mov dword [0x204008],0x400083
    mov dword [0x205000],0x600003
    mov dword [0x205008],0x601001 ; supervisor read-only
    mov dword [0x205010],0x602003
    mov dword [0x205014],0x80000000 ; NX
    mov dword [0x205028],0x604003
    mov dword [0x20502c],0x00080000 ; bit 51 reserved on measured 40-bit EPYC
    mov eax,0x20
    mov cr4,eax
    mov eax,0x200000
    mov cr3,eax
    mov ecx,0xc0000080
    mov eax,0x900
    xor edx,edx
    wrmsr
    mov eax,0x80010033
    mov cr0,eax
    jmp 8:long_mode
BITS 64
%macro GATE 2
    mov rax,%2
    mov word [0x210000+%1*16],ax
    mov word [0x210002+%1*16],8
    mov word [0x210004+%1*16],0x8e00
    shr rax,16
    mov word [0x210006+%1*16],ax
    shr rax,16
    mov dword [0x210008+%1*16],eax
%endmacro
long_mode:
    mov ax,16
    mov ds,ax
    mov es,ax
    mov ss,ax
    mov rsp,0x70000
    xor eax,eax
    mov edi,0x60000
    mov ecx,4096/8
    rep stosq
    mov edi,0x210000
    mov ecx,4096/8
    rep stosq
    GATE 13,gp
    GATE 14,pf
    lidt [rel idtr]
    mov rax,0x3130474e49474150
    mov [0x60000],rax
    mov dword [0x60008],11
    mov rax,0x1122334455667788
    mov [0x600000],rax
    mov rax,0x1020304050607080
    mov [0x401234],rax
    mov dword [0x600ffc],0xdeadbeef
    mov dword [0x601000],0xcafebabe
    mov byte [0x602000],0xc3
checkpoint:
    nop
%macro ACCESS 3
    mov rsi,0x60100+%1*80
    mov rdi,%2
    mov [rsi],rdi
    mov qword [rsi+8],%3
    lea r11,[rel %%resume]
    lea rax,[rel %%memory]
    mov [rsi+56],rax
    xor eax,eax
    mov cr2,rax
%%operation:
%if %3 == 1
%%memory:
    mov rax,[rdi]
    mov [rsi+40],rax
%elif %3 == 2
    mov rax,0x8877665544332211
%%memory:
    mov [rdi],rax
    mov [rsi+40],rax
%else
%%memory:
    call rdi
%endif
%%resume:
%if %3 == 3
    cmp qword [rsi+16],0
    je %%balanced
    add rsp,8 ; remove return address of the faulting authored CALL
%%balanced:
%endif
    mov rax,cr2
    mov [rsi+32],rax
    mov rax,cr3
    mov [rsi+64],rax
    mov rax,rsp
    mov [rsi+72],rax
%endmacro
    ACCESS 0,0xffff800000000000,1
    ACCESS 1,0xffff800000000000,2
    ACCESS 2,0xffff800000201234,1
    ACCESS 3,0xffff800000001000,2
    ACCESS 4,0xffff800000002000,3
    ACCESS 5,0xffff800000004000,1
    ACCESS 6,0xffff800000005000,1
    ACCESS 7,0xffff808000000000,1
    ACCESS 8,0xffff000000000000,1
    ACCESS 9,0xffff800000000ffc,1
    ACCESS 10,0xffff800000000ffc,2
    mov dword [0x6000c],1
complete:
    hlt
    jmp complete
gp:
    push rax
    mov eax,13
    jmp exception
pf:
    push rax
    mov eax,14
exception:
    mov [rsi+16],rax
    mov rax,[rsp+8]
    mov [rsi+24],rax
    mov rax,[rsp+16]
    mov [rsi+48],rax
    mov [rsp+16],r11 ; recovery belongs only to this authored fixture
    pop rax
    add rsp,8
    iretq
align 8
gdtr: dw 23
    dq gdt
gdt: dq 0,0x00af9a000000ffff,0x00cf92000000ffff
idtr: dw 4095
    dq 0x210000
image_end:
