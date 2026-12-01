; SPDX-License-Identifier: MIT
; Original architectural test, no proprietary code or platform contracts.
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
    mov rax, 'P9RING01'
    mov [BOX], rax
    mov al, 0xff
    out 0x21, al
    out 0xa1, al
    call apic_enable
    mov eax, [r11+0x20]
    shr eax, 24
    mov [BOX+24], eax
    call discover_ap
    ; Shared low supervisor PT replaces only the first identity huge page.
    mov edi, 0x1a0000
    mov eax, 3
    mov ecx, 512
.pte:
    stosq
    add eax, 4096
    loop .pte
    ; Guard pages: RSP0, IST1, IST2 on both CPUs.
    %assign g 0
    %rep 6
    mov edi, [guard_pages+g*4]
    shr edi, 12
    mov qword [0x1a0000+rdi*8], 0
    %assign g g+1
    %endrep
    mov rsi, user_blob
    mov edi, USER
    mov ecx, user_end-user_blob
    rep movsb
    ; Install exception gates on IST1, double fault on IST2.
    mov edi, 6
    mov rax, ud_entry
    call gate
    mov edi, 8
    mov rax, df_entry
    call gate
    mov byte [TABLES_PHYS+0x8000+8*16+4], 2
    mov edi, 12
    mov rax, ss_entry
    call gate
    mov edi, 13
    mov rax, gp_entry
    call gate
    mov edi, 14
    mov rax, pf_entry
    call gate
    mov edi, 0x40
    mov rax, timer_entry
    call gate
    mov byte [TABLES_PHYS+0x8000+0x40*16+4], 0
    mov edi, 0x80
    mov rax, int_entry
    call gate
    mov byte [TABLES_PHYS+0x8000+0x80*16+4], 0
    mov byte [TABLES_PHYS+0x8000+0x80*16+5], 0xee
    mov edi, 0x81
    mov rax, int_entry
    call gate
    mov byte [TABLES_PHYS+0x8000+0x81*16+4], 0
    mov rsi, ap_blob
    mov edi, AP_START
    mov ecx, ap_blob_end-ap_blob
    rep movsb
    mov rax, ap_entry
    mov [BOX+48], rax
    mov ebp, CPU0
    call init_cpu
    call start_ap
.online:
    cmp qword [CPU1+ONLINE], 1
    je run_user
    pause
    jmp .online
ap_entry:
    cli
    cld
    mov ebp, CPU1
    mov qword [rbp+ROLE], 1
    call apic_enable
    call init_cpu
    jmp run_user

init_cpu:
    mov rax, 0xc0c0c0c000000000
    or rax, [rbp+ROLE]
    mov [rbp+0x300], rax
    ; Distinct CR3 roots and private data/stack physical mappings.
    mov rax, [rbp+ROLE]
    shl rax, 16
    add eax, 0x180000
    mov [rbp+ROOT_PT], rax
    mov rdi, rax
    mov esi, TABLES_PHYS
    mov ecx, 512
    rep movsq
    mov rdi, [rbp+ROOT_PT]
    add rdi, 4096
    mov esi, TABLES_PHYS+0x1000
    mov ecx, 512
    rep movsq
    mov rdi, [rbp+ROOT_PT]
    add rdi, 8192
    mov esi, TABLES_PHYS+0x4000
    mov ecx, 512
    rep movsq
    mov rbx, [rbp+ROOT_PT]
    lea rax, [rbx+4096+7]
    mov [rbx], rax
    lea rax, [rbx+8192+7]
    mov [rbx+4096], rax
    mov qword [rbx+8192], 0x1a0003
    lea rax, [rbx+12288+7]
    mov [rbx+8192+2*8], rax
    lea rdi, [rbx+12288]
    mov [rbp+UPT], rdi
    push rdi
    xor eax, eax
    mov ecx, 512
    rep stosq
    pop rdi
    mov qword [rdi], USER+5 ; read-only user executable code
    mov rax, [rbp+ROLE]
    shl rax, 12
    add eax, 0x500000
    mov [rbp+UDATA], rax
    mov rdx, 0x8000000000000007
    or rdx, rax
    mov [rdi+0x100*8], rdx
    mov rdx, [rbp+ROLE]
    mov [rax], rdx
    shl edx, 17
    add edx, 0x510000
    mov [rbp+GUARD], rdx
    lea rax, [rdx+8192]
    mov [rbp+UTOP], rax
    add edx, 4096
    mov eax, edx
    shr eax, 12
    sub eax, 0x400
    mov rcx, 0x8000000000000007
    or rcx, rdx
    mov [rdi+rax*8], rcx
    add eax, 16
    add rcx, 0x10000
    mov [rdi+rax*8], rcx
    ; Kernel GS and explicit user FS/GS. SYSCALL itself never SWAPGS.
    mov ecx, 0xc0000100
    mov eax, 0x500000
    xor edx, edx
    wrmsr
    mov ecx, 0xc0000101
    mov eax, ebp
    wrmsr
    mov ecx, 0xc0000102
    mov eax, 0x500100
    wrmsr
    ; Copy descriptors and construct the 16-byte, available TSS descriptor.
    lea rdi, [rbp+GDT]
    mov rsi, gdt_template
    mov ecx, 7
    rep movsq
    lea rax, [rbp+TSS]
    mov word [rbp+GDT+40], 103
    mov [rbp+GDT+42], ax
    shr rax, 16
    mov [rbp+GDT+44], al
    mov byte [rbp+GDT+45], 0x89
    shr rax, 8
    mov [rbp+GDT+47], al
    shr rax, 8
    mov [rbp+GDT+48], eax
    sub rsp, 16
    mov word [rsp], 55
    lea rax, [rbp+GDT]
    mov [rsp+2], rax
    lgdt [rsp]
    add rsp, 16
    mov eax, 0x98000
    mov edx, 0x6a000
    mov ecx, 0x168000
    cmp qword [rbp+ROLE], 0
    je .stacks
    mov eax, 0x78000
    mov edx, 0x6f000
    mov ecx, 0x16d000
.stacks:
    mov [rbp+KTOP], rax
    mov [rbp+ITOP], rdx
    mov [rbp+TSS+4], rax
    mov [rbp+TSS+36], rdx
    mov [rbp+TSS+44], rcx
    mov word [rbp+TSS+102], 104
    mov ax, 0x28
    ltr ax
    str ax
    movzx eax, ax
    mov [rbp+TRSEL], rax
    lidt [idtr]
    mov ecx, 0xc0000080
    rdmsr
    or eax, 0x801 ; SCE and NXE
    wrmsr
    mov ecx, 0xc0000081
    mov eax, 0
    mov edx, 0x00100008
    wrmsr
    mov ecx, 0xc0000082
    mov rax, syscall_entry
    mov rdx, rax
    shr rdx, 32
    wrmsr
    mov ecx, 0xc0000084
    mov eax, 0x44700
    xor edx, edx
    wrmsr
    mov rax, [rbp+ROOT_PT]
    mov cr3, rax
    ; Two full user frames, with distinguishable preserved register values.
    xor ebx, ebx
.context:
    mov rdi, rbx
    shl rdi, 8
    lea rdi, [rbp+rdi+CTX0]
    mov [rdi], rbx ; R15 = task
    mov rax, [rbp+ROLE]
    mov [rdi+8], rax ; R14 = CPU role
    mov rax, 0x1313131313131300
    or rax, rbx
    mov [rdi+16], rax
    mov rax, 0x1212121212121200
    or rax, rbx
    mov [rdi+24], rax
    mov rax, 0xb0b0b0b0b0b0b000
    or rax, rbx
    mov [rdi+88], rax
    %assign n 5
    %rep 5
    mov rax, (0xa0a0a0a000000000+n*0x100)
    or rax, rbx
    mov [rdi+n*8], rax
    %assign n n+1
    %endrep
    mov rax, 0xd0d0d0d000000000
    or rax, rbx
    mov [rdi+96], rax
    mov qword [rdi+F_RIP], U(user_entry)
    mov qword [rdi+F_CS], 0x23
    mov qword [rdi+F_FLAGS], 0x202
    mov rax, rbx
    shl rax, 16
    add rax, [rbp+UTOP]
    mov [rdi+F_RSP], rax
    mov qword [rdi+F_SS], 0x1b
    inc ebx
    cmp ebx, 2
    jb .context
    mov qword [rbp+ONLINE], 1
    ret
run_user:
    mov r11d, LAPIC
    mov dword [r11+0x3e0], 3 ; divide 16
    mov dword [r11+0x320], 0x20040 ; periodic vector 40
    mov dword [r11+0x380], 62500
    mov rsp, [rbp+KTOP]
    sub rsp, FRAME
    mov rdi, rsp
    lea rsi, [rbp+CTX0]
    mov ecx, FRAME/8
    rep movsq
    jmp restore_iret

%macro SAVE 0
    push rax
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro
%macro POP 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax
%endmacro
timer_entry: push 0
    push 0x40
    jmp interrupt_common
int_entry: push 0
    push 0x80
    jmp interrupt_common
ud_entry: push 0
    push 6
    jmp interrupt_common
df_entry: push 8
    jmp interrupt_common
ss_entry: push 12
    jmp interrupt_common
gp_entry: push 13
    jmp interrupt_common
pf_entry: push 14
interrupt_common:
    SAVE
    test byte [rsp+F_CS], 3
    jz .kernel
    swapgs
.kernel:
    cld
    mov rbp, [gs:ROLE] ; obtain role then kernel slot without destroying frame
    shl rbp, 12
    add ebp, CPU0
    mov rax, [rsp+F_VECTOR]
    cmp eax, 0x40
    je timer
    cmp eax, 0x80
    je int_call
    jmp exception
syscall_entry:
    ; Evidence before SWAPGS or RSP assignment: hardware retained both.
    mov [gs:8], rsp
    mov [gs:16], r11
    mov [gs:24], rcx
    swapgs
    mov [gs:USERSP], rsp
    mov rsp, [gs:KTOP]
    push 0x1b
    push qword [gs:USERSP]
    push r11
    push 0x23
    push rcx
    push 0
    push 0x100
    SAVE
    mov rbp, [gs:ROLE]
    shl rbp, 12
    add ebp, CPU0
    mov [rbp+SYSSP], rsp
    pushfq
    pop qword [rbp+SYSMASK]
    cld
    mov rax, [rsp+F_FLAGS]
    mov [rbp+SYSFLAGS], rax
    mov rax, [rbp+CUR]
    inc qword [rbp+rax*8+SYSC0]
    cmp qword [rsp+112], 2
    je readonly_stack
    cmp qword [rsp+112], 3
    je invalid_return
return_sysret:
    mov rax, [rsp+F_RSP]
    mov [rbp+USERSP], rax
    ; Only our fixed, canonical user code/stack may be returned to.
    mov rax, [rsp+F_RIP]
    cmp rax, USER
    jb fail
    cmp rax, USER+4096
    jae fail
    mov rax, [rsp+F_FLAGS]
    mov [rsp+32], rax ; saved R11 becomes SYSRET flags
    mov rax, [rsp+F_RIP]
    mov [rsp+104], rax ; saved RCX becomes SYSRET target
    POP
    mov rsp, [gs:USERSP]
    swapgs
    o64 sysret
readonly_stack:
    mov rax, [rsp+F_RSP]
    dec rax
    shr rax, 12
    sub eax, 0x400
    mov rdi, [rbp+UPT]
    and qword [rdi+rax*8], ~2
    mov rax, [rsp+F_RSP]
    dec rax
    invlpg [rax]
    jmp return_sysret
invalid_return:
    mov [rbp+OUTER], rsp
    push 0x1b
    push qword [rsp+F_RSP+8]
    push 0x202
    push 0x23
    mov rax, 0x0000800000000000
    push rax
bad_iret:
    iretq
bad_iret_resume:
    jmp return_sysret
int_call:
    mov [rbp+IRQSP], rsp
    mov rax, [rbp+CUR]
    inc qword [rbp+rax*8+INTC0]
    cmp qword [rsp+112], 4
    jne restore_iret
    mov [rbp+OUTER], rsp
    mov rsp, 0x94008
    cmp qword [rbp+ROLE], 0
    je kernel_guard
    mov rsp, 0x70008
kernel_guard:
    push rax
kernel_guard_resume:
    jmp restore_iret
timer:
    mov [rbp+TMRSP], rsp
    mov r11d, LAPIC
    mov dword [r11+0xb0], 0
    test byte [rsp+F_CS], 3
    jz fail
    inc qword [rbp+TICKS]
    ; Preserve every GPR and the complete IRET frame in supervisor memory.
    mov rdi, [rbp+CUR]
    shl rdi, 8
    lea rdi, [rbp+rdi+CTX0]
    mov rsi, rsp
    mov ecx, FRAME/8
    rep movsq
    xor qword [rbp+CUR], 1
    mov rsi, [rbp+CUR]
    shl rsi, 8
    lea rsi, [rbp+rsi+CTX0]
    mov rdi, rsp
    mov ecx, FRAME/8
    rep movsq
    mov eax, 0x500000 ; private virtual mapping, not CPU1's physical address
    mov rdx, [rbp+TICKS]
    mov [rax+8], rdx
    cmp rdx, 20
    jb timer_return
    cmp qword [rbp+FAULTS], NFAULT
    jne timer_return
    cmp qword [rbp+SYSC0], 2
    jb timer_return
    cmp qword [rbp+SYSC0+8], 2
    jb timer_return
    cmp qword [rbp+INTC0], 2
    jb timer_return
    cmp qword [rbp+INTC0+8], 2
    jb timer_return
    cmp qword [rax+0x40], 0
    je timer_return
    cmp qword [rax+0x48], 0
    je timer_return
    mov dword [r11+0x320], 0x10000
    mov qword [rbp+DONE], 1
    mov rsp, [rbp+KTOP]
    cmp qword [rbp+ROLE], 0
    jne park
.wait:
    cmp qword [CPU1+DONE], 1
    je passed
    pause
    jmp .wait
timer_return:
    inc qword [rbp+RESTORES]
restore_iret:
    test byte [rsp+F_CS], 3
    jz .kernel
    POP
    add rsp, 16
    swapgs
    iretq
.kernel:
    POP
    add rsp, 16
    iretq

exception:
    ; Even a broken emulator that already changed CPL/GS must be diagnosed
    ; in the physical CPU's record, not corrupt the peer's failure evidence.
    mov r11d, LAPIC
    mov eax, [r11+0x20]
    xor ebp, ebp
    test eax, eax
    setnz bpl
    shl ebp, 12
    add ebp, CPU0
    mov rax, [rbp+FAULTS]
    cmp eax, NFAULT
    jae fail
    imul rdi, rax, 80
    lea rdi, [rbp+rdi+LOG]
    lea rsi, [rsp+F_VECTOR]
    mov ecx, 7
    rep movsq
    mov rdx, cr2
    mov [rdi], rdx
    mov [rdi+8], rsp
    mov ecx, 0xc0000101
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rdi+16], rax
    mov rdx, cr2
    ; Independent authored table: exact vector/error/fault RIP/resume.
    mov rax, [rbp+FAULTS]
    imul rax, 40
    mov rsi, fault_table
    add rsi, rax
    mov rax, [rsi]
    cmp [rsp+F_VECTOR], rax
    jne fail
    mov rax, [rsi+8]
    cmp [rsp+F_ERROR], rax
    jne fail
    mov rax, [rsi+16]
    cmp [rsp+F_RIP], rax
    jne fail
    mov rax, [rbp+ITOP]
    sub rax, FRAME
    cmp rsp, rax
    jne fail
    mov rcx, [rsi+32]
    test rcx, rcx
    jz .cr2_ok
    cmp ecx, 1
    jne .not_supervisor
    mov ecx, ebp
.not_supervisor:
    cmp ecx, 2
    jne .not_guard
    mov rcx, [rbp+GUARD]
.not_guard:
    cmp ecx, 3
    jne .not_ro
    mov rcx, [rbp+UTOP]
    sub rcx, 8
.not_ro:
    cmp ecx, 4
    jne .not_peer
    mov rcx, [rbp+ROLE]
    xor ecx, 1
    shl ecx, 17
    add ecx, 0x511000
.not_peer:
    cmp ecx, 5
    jne .not_kguard
    mov ecx, 0x94000
    cmp qword [rbp+ROLE], 0
    je .not_kguard
    mov ecx, 0x70000
.not_kguard:
    cmp ecx, 6
    jne .not_peer_kernel
    mov rcx, [rbp+ROLE]
    xor ecx, 1
    shl ecx, 12
    add ecx, CPU0+0x300
.not_peer_kernel:
    cmp rdx, rcx
    jne fail
.cr2_ok:
    mov rax, [rsi+24]
    mov [rsp+F_RIP], rax
    cmp qword [rbp+FAULTS], 5
    jne .not_stack
    mov rax, [rbp+UTOP]
    mov [rsp+F_RSP], rax
    dec rax
    mov rcx, rax
    shr rax, 12
    sub eax, 0x400
    mov rdi, [rbp+UPT]
    or qword [rdi+rax*8], 2
    invlpg [rcx]
.not_stack:
    cmp qword [rbp+FAULTS], 8
    jb .user
    cmp qword [rbp+FAULTS], 10
    jae .user
    mov rax, [rbp+OUTER]
    mov [rsp+F_RSP], rax
.user:
    inc qword [rbp+FAULTS]
    jmp restore_iret
fail_acpi:
fail:
    cli
    mov [BOX+16], rsp
    mov [BOX+32], rbp
    mov qword [BOX+8], 3
    mov rsi, fail_msg
    call puts
    jmp wait_host
passed:
    mov qword [BOX+8], 2
    mov rsi, pass_msg
    call puts
wait_host:
    cmp dword [BOX+0xf4], 1
    je .exit
    pause
    jmp wait_host
.exit:
    mov al, 0x10
    cmp qword [BOX+8], 2
    je .send
    inc al
.send:
    mov dx, 0xf4
    out dx, al
park:
    cli
    hlt
    jmp park
puts:
    lodsb
    test al, al
    jz .done
    mov dx, 0x402
    out dx, al
    jmp puts
.done: ret

%include "platform.inc"
align 8
gdt_template:
    dq 0, 0x00af9a000000ffff, 0x00cf92000000ffff
    dq 0x00cff2000000ffff, 0x00affa000000ffff, 0, 0
idtr: dw 4095
    dq TABLES_PHYS+0x8000
guard_pages: dd 0x94000, 0x70000, 0x65000, 0x6a000, 0x163000, 0x168000
pass_msg: db 'RING:PASS',10,0
fail_msg: db 'RING:FAIL',10,0
ap_blob: incbin "ap-start.bin"
ap_blob_end:
align 16
user_blob:
user_entry:
    test r15, r15
    jnz user_loop
supervisor_fault:
    mov rax, r14
    shl eax, 12
    add eax, CPU0
supervisor_site:
    mov rax, [rax]
cli_site:
    cli
int_dpl_site:
    int 0x81
noncanonical_start:
    mov rax, 0x0000800000000000
noncanonical_site:
    mov rax, [rax]
guard_start:
    mov rax, rsp
    sub rax, 8192
guard_site:
    mov [rax], rax
ro_start:
    mov eax, 2
    syscall
ro_site:
    push rax
nx_start:
    mov eax, 0x500000
    jmp rax
nx_resume:
    mov rax, r14
    xor eax, 1
    shl eax, 17
    add eax, 0x511000
peer_site:
    mov [rax], rax
iret_start:
    mov eax, 3
    syscall
    mov eax, 4
    int 0x80
peer_kernel_start:
    mov rax, r14
    xor eax, 1
    shl eax, 12
    add eax, CPU0+0x300
peer_kernel_site:
    mov [rax], rax
user_loop:
    cmp r14, [fs:0]
    jne user_failure
    mov rax, 0xb0b0b0b0b0b0b000
    or rax, r15
    cmp rbx, rax
    jne user_failure
    mov rax, 0x1212121212121200
    or rax, r15
    cmp r12, rax
    jne user_failure
    mov rax, 0x1313131313131300
    or rax, r15
    cmp r13, rax
    jne user_failure
    %assign n 5
    %define reg r10
    %rep 5
    mov rax, (0xa0a0a0a000000000+n*0x100)
    or rax, r15
    %if n == 5
    cmp r10, rax
    %elif n == 6
    cmp r9, rax
    %elif n == 7
    cmp r8, rax
    %elif n == 8
    cmp rdi, rax
    %else
    cmp rsi, rax
    %endif
    jne user_failure
    %assign n n+1
    %endrep
    mov rax, 0xd0d0d0d000000000
    or rax, r15
    cmp rdx, rax
    jne user_failure
    cmp rbp, [fs:r15*8+0x40]
    jne user_failure
    inc rbp
    mov [fs:r15*8+0x40], rbp
    mov rax, [fs:8]
    cmp rax, [fs:r15*8+0x20]
    je user_loop
    mov [fs:r15*8+0x20], rax
    ; Verify IF/DF/CF survive both entry/return mechanisms; SF_MASK
    ; clears DF in the kernel and R11 preserves the user flags.
    std
    stc
    mov eax, 1
    syscall
after_syscall:
    pushfq
    cmp eax, 1
    jne user_failure
    pop rax
    and eax, 0x601
    cmp eax, 0x601
    jne user_failure
    cmp rcx, U(after_syscall)
    jne user_failure
    mov rax, r11
    and eax, 0x601
    cmp eax, 0x601
    jne user_failure
    mov ecx, 0xcafe1234
    mov r11d, 0x1234cafe
    mov eax, 0
    int 0x80
    pushfq
    cmp eax, 0
    jne user_failure
    pop rax
    ; CMP changed CF before INT, but IF and DF must remain.
    and eax, 0x600
    cmp eax, 0x600
    jne user_failure
    cmp ecx, 0xcafe1234
    jne user_failure
    cmp r11d, 0x1234cafe
    jne user_failure
    cld
    jmp user_loop
user_failure:
    ud2
user_end:
%if user_end-user_blob > 4096
%error user code exceeds one mapped page
%endif
align 8
fault_table:
    dq 14, 5, U(supervisor_site), U(cli_site), 1
    dq 13, 0, U(cli_site), U(int_dpl_site), 0
    dq 13, 0x40a, U(int_dpl_site), U(noncanonical_start), 0
    dq 13, 0, U(noncanonical_site), U(guard_start), 0
    dq 14, 6, U(guard_site), U(ro_start), 2
    dq 14, 7, U(ro_site), U(nx_start), 3
    dq 14, 21, 0x500000, U(nx_resume), 0x500000
    dq 14, 6, U(peer_site), U(iret_start), 4
    dq 13, 0, bad_iret, bad_iret_resume, 0
    dq 14, 2, kernel_guard, kernel_guard_resume, 5
    dq 14, 7, U(peer_kernel_site), U(user_loop), 6
metadata:
    db 'P9META01'
    dq U(user_entry), U(user_failure), fault_table-KERNEL_VA
