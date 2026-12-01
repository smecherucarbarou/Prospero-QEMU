%ifdef HV_TMR_LAB
%include "experimental-hv-tmr-caller.inc"
%else
; Independently authored L2. These are lab GPAs and a lab command, with no I/O.
%define DESC 0x70000
%define BUFFER 0x70080

%macro mailbox_call 5
    mov eax,SELECTOR
    mov ebx,ABI_VERSION
    mov ecx,%2
    mov edx,%1
    mov esi,%3
    call test_wrapper
    cmp rax,%4
    jne rejected
    cmp r8,%5
    jne rejected
%endmacro

%macro prepare 0
    mailbox_call 0,BUFFER,16,0,1
    mov dword [DESC],32
    mov dword [DESC+4],0
    mov dword [DESC+8],1
    mov dword [DESC+12],0xdecafbad
    mov qword [DESC+16],BUFFER
    mov qword [DESC+24],16
%endmacro

%macro complete 0
    mailbox_call 2,DESC,0,0,3
    cmp dword [DESC+4],0
    jne rejected
%endmacro

%if MAILBOX_CASE == 2
    mailbox_call 2,DESC,0,0x1004,0
    prepare
    mailbox_call 1,0x72000,0x76,0x1003,1
    mailbox_call 1,0x71000,0x75,0x1002,1
    mailbox_call 3,0,0,0,0
%else
    prepare
    mailbox_call 1,DESC,0x75,0,2
%if MAILBOX_CASE == 1
    mailbox_call 2,DESC,1,0x1006,4
    mailbox_call 3,0,0,0,0
    prepare
    mailbox_call 1,DESC,0x75,0,2
%endif
%if MAILBOX_CASE == 3
    mov dword [DESC+12],0xdeadcafe
    mailbox_call 2,DESC,0,0x1005,2
    mailbox_call 3,0,0,0,0
%else
    complete
%endif
%endif
    jmp guest_finished
%endif
