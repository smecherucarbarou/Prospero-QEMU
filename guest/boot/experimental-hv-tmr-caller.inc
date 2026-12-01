; Explicit lab GPA requests and expected results authored independently of the host.
%define DESC 0x70000
%macro tmr_call 6
    mov eax,SELECTOR
    mov ebx,1
    mov ecx,%2
    mov edx,%1
    mov esi,%3
    mov edi,%4
    call test_wrapper
    cmp rax,%5
    jne rejected
    cmp r8,%6
    jne rejected
%endmacro
%macro tmr_prepare 2
    tmr_call 0,%2,0x10000,%1,0,1
    mov dword [DESC],32
    mov dword [DESC+4],0
    mov dword [DESC+8],%1
    mov dword [DESC+12],0
    mov qword [DESC+16],%2
    mov qword [DESC+24],0x10000
    tmr_call 4,DESC,0,%1,0,2
%endmacro
%macro tmr_submit 1
    tmr_call 1,DESC,0x75,%1,0,3
    tmr_call 5,DESC,0,%1,0,4
%endmacro
%if MAILBOX_CASE == 2
    tmr_call 0,0x80000,0x10000,1,0x1008,0
    tmr_call 0,0x320000,0x10000,1,0x1001,0
    tmr_call 0,0x300001,0x10000,1,0x1007,0
    tmr_call 0,0x310000,0x20000,1,0x1001,0
    tmr_call 6,0,0,1,0x1003,8
    tmr_call 0,0x300000,0x10000,6,0x1005,8
%else
    tmr_prepare 1,0x300000
    tmr_submit 1
%if MAILBOX_CASE == 1
    tmr_call 2,DESC,0,1,0,5
    tmr_prepare 6,0x310000
    tmr_submit 6
    tmr_call 2,DESC,1,6,0x1006,6
    tmr_call 3,0,0,6,0,7
%else
    tmr_call 2,DESC,0,1,0,5
%if MAILBOX_CASE == 3
    tmr_prepare 6,0x310000
    tmr_submit 6
    tmr_call 2,DESC,0,6,0,5
%endif
%endif
%endif
    jmp guest_finished
