# Nested and overlapping stack accesses. See test/Lift/overlap.test.
        .intel_syntax noprefix
        .text
        .globl halves
halves:
        sub     rsp, 24
        movups  xmmword ptr [rsp], xmm0
        mov     rax, qword ptr [rsp]
        add     rax, qword ptr [rsp + 8]
        add     rsp, 24
        ret
        .globl field
field:
        sub     rsp, 24
        mov     qword ptr [rsp + 8], rcx
        mov     dword ptr [rsp + 12], edx
        mov     byte ptr [rsp + 8], r8b
        mov     rax, qword ptr [rsp + 8]
        movzx   ecx, word ptr [rsp + 10]
        add     rax, rcx
        add     rsp, 24
        ret

# Two qwords that overlap without a widest access: stays in memory.
        .globl misaligned
misaligned:
        sub     rsp, 24
        mov     qword ptr [rsp], rcx
        mov     qword ptr [rsp + 4], rdx
        mov     rax, qword ptr [rsp]
        add     rsp, 24
        ret
