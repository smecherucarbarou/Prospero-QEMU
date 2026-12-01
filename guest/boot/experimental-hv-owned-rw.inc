; Input RDI,RCX; no writes or dereferences.
hv_descriptor_owned_rw:
    mov eax,0x1001
    test rcx,rcx
    jz .done
    cmp rcx,256
    ja .done
    mov rax,rdi
    add rax,rcx
    jc .range
    cmp rdi,0x70000
    jb .range
    cmp rax,0x71000
    jbe .ok
    cmp rdi,0x71000
    jb .range
    cmp rax,0x72000
    ja .range
    mov eax,0x1002
    ret
.ok:
    xor eax,eax
    ret
.range:
    mov eax,0x1001
.done:
    ret
