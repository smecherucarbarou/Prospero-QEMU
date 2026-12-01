; SPDX-License-Identifier: MIT
; independently authored x86-64 graphics guest.
BITS 64
DEFAULT ABS
%include "layout.inc"
ORG KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
entry:
    cli
    cld
    mov rbp,rdi
    mov r13,INFO_PHYS+0x100
    mov rdi,r13
    xor eax,eax
    mov ecx,8
    rep stosq
    mov rax,'P5GFX001'
    mov [r13],rax
    mov dword [r13+8],1
    call serial_init
    mov rsi,msg_entry
    call puts
    mov rax,0x31303042414c3550
    cmp [rbp],rax
    jne fail_mode
    mov rax,cr3
    cmp rax,TABLES_PHYS
    jne fail_mode
    mov r8d,0x80000000
    mov r9d,32
.pci:
    mov ecx,r8d
    call pci_read
    cmp eax,0x11111234
    je .found
    add r8d,0x800
    dec r9d
    jnz .pci
    mov dword [r13+52],1
    mov rsi,msg_no_device
    jmp fail
.found:
    mov [r13+48],r8d
    lea ecx,[r8+4]
    call pci_read
    or ax,2 ; memory enable, leave W1C status bits untouched
    out dx,ax
    lea ecx,[r8+0x10]
    call pci_read
    test eax,7 ; bounded 32-bit memory BAR only
    jnz fail_mode
    and eax,0xfffffff0
    jz fail_mode
    mov r15d,eax
    mov [r13+36],eax
    lea ecx,[r8+0x18]
    call pci_read
    test eax,0xfff
    jnz fail_mode
    mov r14d,eax
    test eax,eax
    jz fail_mode
    mov [r13+40],eax
    cmp word [r14+0x500],0xb0c5
    jne fail_mode
    movzx eax,word [r14+0x514]
    shl rax,16
    cmp rax,FB_BYTES
    jb fail_mode
    mov rax,r15
    add rax,FB_BYTES
    mov rdx,0x100000000
    cmp rax,rdx
    ja fail_mode
    mov word [r14+0x508],0
    mov word [r14+0x502],FB_WIDTH
    mov word [r14+0x504],FB_HEIGHT
    mov word [r14+0x506],32
    mov word [r14+0x50c],FB_VIRTUAL_WIDTH
    mov word [r14+0x510],0
    mov word [r14+0x512],0
    mov dword [r14+0x604],0x1e1e1e1e
    mov word [r14+0x508],0x41
    cmp word [r14+0x502],FB_WIDTH
    jne fail_mode
    cmp word [r14+0x504],FB_HEIGHT
    jne fail_mode
    cmp word [r14+0x506],32
    jne fail_mode
    cmp word [r14+0x50c],FB_VIRTUAL_WIDTH
    jne fail_mode
    cmp dword [r14+0x604],0x1e1e1e1e
    jne fail_mode
    mov dword [r13+20],FB_WIDTH
    mov dword [r13+24],FB_HEIGHT
    mov dword [r13+28],FB_STRIDE
    mov dword [r13+32],1 ; BGRX8888 little-endian
    mov dword [r13+44],FB_BYTES
    mov dword [r13+60],32
    mov r12d,1
.frame:
    call render
    mov rsi,r15
    mov ecx,FB_BYTES
    mov eax,2166136261
.checksum:
    movzx edx,byte [rsi]
    xor eax,edx
    imul eax,eax,16777619
    inc rsi
    loop .checksum
    mov [r13+56],eax
    sfence
    mov [r13+12],r12d ; publish complete frame after pixel stores/checksum
    mov rsi,msg_ready
    call puts
    mov al,r12b
    add al,'0'
    call putc
    mov rsi,newline
    call puts
.ack:
    mov eax,[r13+16]
    cmp eax,r12d
    jb .ack
    ja fail_ack
    cmp r12d,3
    je .done
    inc r12d
    jmp .frame
.done:
    mov rsi,msg_done
    call puts
.idle:
    hlt
    jmp .idle
pci_read:
    mov eax,ecx
    mov dx,0xcf8
    out dx,eax
    mov dx,0xcfc
    in eax,dx
    ret

; Rectangle: color EAX, x EBX, y ECX, width EDX, height ESI.
; Persistent stage/mailbox/MMIO/framebuffer registers R12..R15 are untouched.
rect:
    mov r8d,eax
    mov r9d,edx
    mov r10d,esi
    mov edi,ecx
    imul edi,FB_STRIDE
    lea edi,[rdi+rbx*4]
    add rdi,r15
    mov r11d,FB_STRIDE
    lea edx,[r9*4]
    sub r11d,edx
.row:
    mov eax,r8d
    mov ecx,r9d
    rep stosd
    add rdi,r11
    dec r10d
    jnz .row
    ret

; Text: RSI string, EBX x, ECX y, EAX color, EDX integer scale.
text:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    mov rbp,rsi
    mov r12d,edx
    mov r13d,eax
    mov r14d,ecx
.char:
    movzx eax,byte [rbp]
    inc rbp
    test eax,eax
    jz .done
    sub eax,32
    cmp eax,63
    ja .space
    imul eax,7
    lea r8,[font_data+rax]
    xor r9d,r9d
.row:
    movzx r10d,byte [r8+r9]
    xor r11d,r11d
.col:
    mov eax,4
    sub eax,r11d
    bt r10d,eax
    jnc .next_col
    mov edi,r11d
    imul edi,r12d
    add edi,ebx
    shl edi,2
    mov edx,r9d
    imul edx,r12d
    add edx,r14d
    imul edx,FB_STRIDE
    add edi,edx
    add rdi,r15
    mov esi,r12d
.block_row:
    mov eax,r13d
    mov ecx,r12d
    rep stosd
    mov edx,r12d
    shl edx,2
    neg edx
    add edx,FB_STRIDE
    add rdi,rdx
    dec esi
    jnz .block_row
.next_col:
    inc r11d
    cmp r11d,5
    jb .col
    inc r9d
    cmp r9d,7
    jb .row
.space:
    lea eax,[r12+r12*2]
    lea ebx,[rbx+rax*2]
    jmp .char
.done:
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

%macro RECT 5
    mov eax,%1
    mov ebx,%2
    mov ecx,%3
    mov edx,%4
    mov esi,%5
    call rect
%endmacro
%macro TEXT 6
    mov rsi,%1
    mov ebx,%2
    mov ecx,%3
    mov eax,%4
    mov edx,%5
    call text
%endmacro
%macro CARD 3
    RECT 0x16243b,32,%2,FB_WIDTH-64,44
    mov eax,0x4b5b70
    cmp r12d,%1
    jb %%pending
    mov eax,0x3ddd99
%%pending:
    mov ebx,48
    mov ecx,%2+13
    mov edx,18
    mov esi,18
    call rect
    TEXT %3,84,%2+15,0xe9f1ff,2,0
%endmacro
render:
    mov rdi,r15
    mov eax,0x0b1222
    mov ecx,FB_BYTES/4
    rep stosd
%if FB_VIRTUAL_WIDTH > FB_WIDTH
    mov rdi,r15
    add rdi,FB_WIDTH*4
    mov ebp,FB_HEIGHT
.padding:
    mov eax,0x00ff00ff
    mov ecx,FB_VIRTUAL_WIDTH-FB_WIDTH
    rep stosd
    add rdi,FB_WIDTH*4
    dec ebp
    jnz .padding
%endif
    RECT 0x3dddcc,0,0,FB_WIDTH,8
    TEXT title,32,32,0xe9f1ff,3,0
    TEXT subtitle,32,76,0x94abc9,1,0
    TEXT mode_label,32,104,0x94abc9,1,0
    mov eax,r12d
    add al,'0'
    mov [stage_label],al
    TEXT stage_label,FB_WIDTH-100,38,0x3dddcc,2,0
    CARD 1,144,row_cpu
    CARD 2,200,row_pci
    CARD 3,256,row_pixels
%assign i 0
%rep 8
    mov eax,[bar_colors+i*4]
    mov ebx,32+i*((FB_WIDTH-64)/8)
    mov ecx,FB_HEIGHT-64
    mov edx,(FB_WIDTH-64)/8
    mov esi,24
    call rect
%assign i i+1
%endrep
    TEXT footer,32,FB_HEIGHT-25,0x94abc9,1,0
    ret
serial_init:
    mov dx,0x3f9
    xor al,al
    out dx,al
    mov dx,0x3fb
    mov al,0x80
    out dx,al
    mov dx,0x3f8
    mov al,1
    out dx,al
    mov dx,0x3f9
    xor al,al
    out dx,al
    mov dx,0x3fb
    mov al,3
    out dx,al
    ret
puts:
    lodsb
    test al,al
    jz .done
    call putc
    jmp puts
.done:ret
putc:
    mov dx,0x402
    out dx,al
    mov dx,0x3f8
    out dx,al
    ret
fail_mode:
    mov dword [r13+52],2
    mov rsi,msg_mode
    jmp fail
fail_ack:
    mov dword [r13+52],3
    mov rsi,msg_ack
fail:
    call puts
    mov dx,0xf4
    mov al,0x11
    out dx,al
    cli
    hlt
    jmp $
title:db 'PS5LAB / GRAPHICS',0
subtitle:db 'OWN X86-64 GUEST - PCI FRAMEBUFFER',0
footer:db 'CPU PIXELS -> QEMU SDL / PIXMAN',0
row_cpu:db 'CPU LONG MODE',0
row_pci:db 'PCI FRAMEBUFFER',0
row_pixels:db 'PIXEL OUTPUT READY',0
stage_label:db '1/3',0
msg_entry:db 'GFX:entry64',10,0
msg_ready:db 'GFX:FRAME_READY ',0
msg_done:db 'GFX:COMPLETE synthetic-only',10,0
msg_no_device:db 'GFX:FAIL reason=pci-display-missing',10,0
msg_mode:db 'GFX:FAIL reason=mode-contract',10,0
msg_ack:db 'GFX:FAIL reason=frame-ack',10,0
newline:db 10,0
bar_colors:dd 0x000000,0xffffff,0xff0000,0x00ff00,0x0000ff,0xffff00,0x00ffff,0xff00ff
%include "font.inc"
align 4096,db 0
times 8192 db 0 ; final two pages reserved by the shared loader
image_end:
