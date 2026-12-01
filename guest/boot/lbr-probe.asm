; SPDX-License-Identifier: MIT
; Independently authored laboratory probe. No Sony bytes or boot contract.
BITS 64
DEFAULT ABS
%include "layout.inc"
ORG KERNEL_VA
times KERNEL_ENTRY-KERNEL_VA db 0
code_start:
%define BOX 0x60000
%define IDT 0x65000
%macro CONTROL 1
    mov ecx, 0x1d9
    mov eax, %1
    xor edx, edx
    wrmsr
%endmacro
; Inline: snapshots must not introduce CALL/JMP/LOOP into the measured history.
%macro SNAP 1
%assign n 0
%rep 5
    mov ecx, 0x1d9 + n
%if n > 0
    inc ecx
%endif
    rdmsr
    mov [BOX+0x100+%1*40+n*8], eax
    mov [BOX+0x104+%1*40+n*8], edx
%assign n n+1
%endrep
%endmacro
%macro GATE 2
    mov rax, %2
    mov word [IDT+%1*16], ax
    mov word [IDT+%1*16+2], 8
    mov word [IDT+%1*16+4], 0x8e00
    shr rax, 16
    mov word [IDT+%1*16+6], ax
    shr rax, 16
    mov dword [IDT+%1*16+8], eax
    mov dword [IDT+%1*16+12], 0
%endmacro
    jmp start
    times 8-($-code_start) db 0
    dq 0x3142524c354c5053
    dq checkpoint, restored, reset_ready, ap_entry
    dq jmp_from, jmp_to, jcc_from, jcc_to, keep_from, keep_to
    dq loop_from, loop_to, call_from, call_to, ret_from, ret_to
    dq indirect_from, indirect_to, exc_prev_from, exc_prev_to
    dq gp_site, gp_first, nested_site, gp_second
    dq db_prev_from, db_prev_to, icebp_site, db_handler, after_icebp
    dq int_prev_from, int_prev_to, int_site, int_handler, after_int
    dq int_iret, ap_from, ap_to
start:
    cli
    cld
    ; RAM survives system_reset. Capture reset values BEFORE any branch.
    SNAP 0
reset_ready:
    cmp dword [BOX+8], 1
    je reset_halt
    mov dword [BOX+8], 1
    GATE 13, gp_access
    GATE 1, db_handler
    GATE 3, int_handler
    lidt [idtr]
    CONTROL 0x3c
    SNAP 1
    ; All diagnostic registers are read-only, including writes of zero.
%assign msr 0x1db
%rep 4
%assign val 0
%rep 2
    mov ecx, msr
    mov eax, val
    xor edx, edx
    wrmsr
%assign val 1
%endrep
%assign msr msr+1
%endrep
    ; Valid-but-unsupported BTF, ROErrorOnWrite1 bit6, reserved bits7/63.
%rep 1
%assign bit 1
%rep 4
    mov ecx, 0x1d9
    mov rax, 1 << bit
    mov rdx, rax
    shr rdx, 32
    wrmsr
%if bit == 1
%assign bit 6
%elif bit == 6
%assign bit 7
%else
%assign bit 63
%endif
%endrep
%endrep
    ; Unknown Sony register families stay unsupported.
%assign msr 0xc0000110
%rep 8
    mov ecx, msr
    rdmsr
%assign msr msr+1
%endrep
    mov ecx, 0xc000010f
    mov eax, 1
    xor edx, edx
    wrmsr
    SNAP 2
    CONTROL 0x3d
jmp_from: jmp jmp_to
    ud2
jmp_to: SNAP 3
    test eax, eax
jcc_from: jz jcc_to
    ud2
jcc_to: SNAP 4
keep_from: jmp keep_to
keep_to:
    xor eax, eax
    jnz start
    SNAP 5
    mov ecx, 2
loop_from: loop loop_to
    ud2
loop_to: SNAP 6
call_from: call call_to
ret_to:
    SNAP 8
    mov rax, indirect_to
indirect_from: jmp rax
    ud2
call_to:
    SNAP 7
ret_from: ret
indirect_to:
    SNAP 9
    ; A genuine #GP whose handler immediately causes a second #GP.
    GATE 13, gp_first
exc_prev_from: jmp exc_prev_to
exc_prev_to:
    mov ecx, 0xc0000110
gp_site: rdmsr
    ; First handler returns to here only in this OWN test guest.
    SNAP 13
    GATE 13, gp_access
db_prev_from: jmp db_prev_to
db_prev_to:
icebp_site: db 0xf1
after_icebp:
    SNAP 15
    CONTROL 1
int_prev_from: jmp int_prev_to
int_prev_to:
int_site: int3
after_int:
    SNAP 17
    CONTROL 0x3d
    ; Start a second CPU while BSP history remains frozen at a known branch.
    mov rax, ap_entry
    mov [BOX+48], rax
    mov rsi, ap_blob
    mov edi, 0x10000
    mov ecx, ap_blob_end-ap_blob
    rep movsb
    mov r11, 0xfee00000
    mov dword [r11+0x310], 1 << 24
    mov dword [r11+0x300], 0xc500
    mov ecx, 2000000
.delay: pause
    loop .delay
    mov dword [r11+0x310], 1 << 24
    mov dword [r11+0x300], 0x8500
    mov dword [r11+0x310], 1 << 24
    mov dword [r11+0x300], 0x4610
.wait_ap:
    cmp dword [BOX+16], 1
    jne .wait_ap
    SNAP 20
    CONTROL 0x3c
    SNAP 20
checkpoint:
    ; Host resumes this own gate and pauses through QMP before migration.
    ; LBR is disabled, preserving nonzero records across this polling loop.
    cmp dword [BOX+20], 0
    je checkpoint
    SNAP 21
restored:
    hlt
    jmp restored
reset_halt:
    hlt
    jmp reset_halt
gp_access:
    inc dword [BOX+12]
    ; Owned test only: recover from this probe's two-byte RDMSR/WRMSR.
    add qword [rsp+8], 2
    add rsp, 8
    iretq
gp_first:
    SNAP 10
    GATE 13, gp_second
    mov ecx, 0xc0000110
nested_site: rdmsr
    SNAP 12
    add qword [rsp+8], 2
    add rsp, 8
    iretq
gp_second:
    SNAP 11
    add qword [rsp+8], 2
    add rsp, 8
    iretq
db_handler:
    SNAP 14
    iretq
int_handler:
    SNAP 16
int_iret: iretq
ap_entry:
    SNAP 18
    CONTROL 1
ap_from: jmp ap_to
ap_to:
    SNAP 19
    mov dword [BOX+16], 1
    hlt
    jmp ap_to
idtr: dw 4095
    dq IDT
ap_blob: incbin "ap-start.bin"
ap_blob_end:
    times 0x3000-($-code_start) db 0
