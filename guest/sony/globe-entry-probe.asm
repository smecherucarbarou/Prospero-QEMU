; SPDX-License-Identifier: MIT
; Laboratory-only long-mode entry probe. No Sony arguments or runtime objects.
BITS 32
DEFAULT ABS
%define LOAD 0x100000
%define TABLES 0x200000
%ifndef STACK_TOP
%define STACK_TOP 0x71000
%endif
%define SONY_ENTRY 0xffffffff80450280
ORG LOAD
header:
    dd 0x1badb002, 0x10003, -(0x1badb002 + 0x10003)
    dd header, header, image_end, image_end, start
; Read-only build metadata for the observer, not Sony loader metadata.
    dq long_mode, exception_stop, synthetic_idt, image_end
%ifdef LAB_CPUID_CAPTURE
    dq cpuid_capture_stop, 0x300000
%endif
%ifdef LAB_DEBUGEXT_CAPTURE
    dq debugext_stop, debugext_gp, 0x300000, debugext_read, debugext_write
%endif
start:
    cli
    cld
    cmp eax, 0x2badb002
    jne exception_stop
    lgdt [gdtr]
    mov eax, 0x20                 ; synthetic CR4: PAE only
    mov cr4, eax
    mov eax, TABLES
    mov cr3, eax
    mov ecx, 0xc0000080
    mov eax, 0x900                ; EFER.LME + NXE, not a Sony MSR contract
    xor edx, edx
    wrmsr
    mov eax, 0x80010033           ; PG, WP, NE, ET, MP, PE
    mov cr0, eax
    jmp 8:long_mode
BITS 64
long_mode:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax
    xor edx, edx
    mov ecx, 0xc0000100           ; explicit laboratory FS_BASE=0
    wrmsr
    mov ecx, 0xc0000101           ; GS_BASE=0; never consumed by this probe
    wrmsr
    mov ecx, 0xc0000102           ; KERNEL_GS_BASE=0
    wrmsr
    lidt [rel idtr]
    mov word [abs 0x472], 0       ; documented write-observation baseline
%ifdef LAB_ARGUMENT_PFNS
    ; New opt-in prefix experiment only. Laboratory page reservations, not
    ; captured Sony arguments. Never dereferenced by the admitted prefix.
    mov dword [abs STACK_TOP], 0
    mov dword [abs STACK_TOP+4], LAB_MODULE_PFN
    mov dword [abs STACK_TOP+8], LAB_END_PFN
%endif
    xor eax, eax
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    mov rsp, STACK_TOP
    push qword 2
    popfq
%ifdef LAB_CPUID_CAPTURE
    ; Independent CPU measurement only. No Sony image is staged in this mode.
    mov rdi, 0x300000
    mov dword [rdi], 0x43505549
%ifdef LAB_CPUID_HYPERVISOR
    mov dword [rdi+4], 1184       ; Add two measured TCG hypervisor leaves.
%else
    mov dword [rdi+4], 1152       ; (33 standard + 39 extended) * 16 subleaves
%endif
    add rdi, 16
    xor r9d, r9d
cpuid_leaf:
    xor r10d, r10d
cpuid_subleaf:
    mov eax, r9d
    mov ecx, r10d
    mov [rdi], eax
    mov [rdi+4], ecx
    cpuid
    mov [rdi+8], eax
    mov [rdi+12], ebx
    mov [rdi+16], ecx
    mov [rdi+20], edx
    add rdi, 24
    inc r10d
    cmp r10d, 16
    jb cpuid_subleaf
    inc r9d
    cmp r9d, 0x21
%ifdef LAB_CPUID_HYPERVISOR
    je cpuid_hypervisor
    cmp r9d, 0x40000002
%endif
    je cpuid_extended
    cmp r9d, 0x80000027
    jb cpuid_leaf
cpuid_capture_stop:
    cli
    hlt
    jmp cpuid_capture_stop
cpuid_extended:
    mov r9d, 0x80000000
    jmp cpuid_leaf
%ifdef LAB_CPUID_HYPERVISOR
cpuid_hypervisor:
    mov r9d, 0x40000000
    jmp cpuid_leaf
%endif
%endif
%ifdef LAB_DEBUGEXT_CAPTURE
%include "debugextn-capture.inc"
%endif
    jmp qword [rel entry_pointer]
exception_stop:
    ; Hardware breakpoint target. No recovery, IRET, exception suppression
    ; or Sony code substitution. Preserve the CPU exception frame in RAM.
    cli
    hlt
    jmp exception_stop
align 8
entry_pointer: dq SONY_ENTRY
gdt: dq 0, 0x00af9b000000ffff, 0x00cf93000000ffff
%ifdef LAB_NATIVE_GDT_COMPAT
    ; Fail-stop gate selector 0x20 remains valid when the original kernel
    ; replaces the GDT with its own 0x20/0x28 kernel code/data descriptors.
    dq 0, 0x00af9b000000ffff, 0x00cf93000000ffff
%endif
gdt_end:
gdtr: dw gdt_end-gdt-1
    dd gdt
idtr: dw 32*16-1
    dq synthetic_idt
align 16
synthetic_idt:
%assign lab_vector 0
%rep 32
%ifdef LAB_DEBUGEXT_CAPTURE
%if lab_vector = 13
%define lab_gate debugext_gp
%else
%define lab_gate exception_stop
%endif
%else
%define lab_gate exception_stop
%endif
    dw (lab_gate - $$ + LOAD) & 0xffff
%ifdef LAB_NATIVE_GDT_COMPAT
    dw 0x20
%else
    dw 8
%endif
    db 0, 0x8e
    dw ((lab_gate - $$ + LOAD) >> 16) & 0xffff
    dd 0, 0
%assign lab_vector lab_vector+1
%endrep
image_end:
