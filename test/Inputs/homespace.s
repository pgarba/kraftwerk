# Win64 functions that use their home space (the 32 bytes above the return
# address) as scratch. See test/Lift/homespace.test.
        .intel_syntax noprefix
        .text

# Spills rcx and rdx into the home space and reads them back.
        .globl  home_sum
home_sum:
        mov     qword ptr [rsp + 8], rcx
        mov     qword ptr [rsp + 16], rdx
        mov     rax, qword ptr [rsp + 8]
        imul    rax, rax, 3
        add     rax, qword ptr [rsp + 16]
        ret

# The same with a frame: the home space is reached through rsp + 40 after
# allocating 32 bytes, and narrow accesses mix with the spills.
        .globl  home_frame
home_frame:
        mov     qword ptr [rsp + 8], rcx
        mov     dword ptr [rsp + 24], r8d
        sub     rsp, 32
        mov     qword ptr [rsp], rdx
        mov     rax, qword ptr [rsp + 40]
        add     rax, qword ptr [rsp]
        movsxd  rcx, dword ptr [rsp + 56]
        sub     rax, rcx
        add     rsp, 32
        ret
