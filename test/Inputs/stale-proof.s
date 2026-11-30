# A branch that is constant on the only path the first lift knows, but not
# on a second path into the same code that a computed jump only reveals one
# resolution iteration later. See test/Lift/stale-proof.test.
        .intel_syntax noprefix
        .text
        .globl stale
stale:
        test    edi, edi
        jz      .Lother
        # eax = (esi ^ edx) + 2 * (esi & edx) - (esi + edx) == 0
        mov     eax, esi
        xor     eax, edx
        mov     ecx, esi
        and     ecx, edx
        lea     eax, [rax + 2*rcx]
        mov     ecx, esi
        add     ecx, edx
        sub     eax, ecx
.Lmerge:
        test    eax, eax
        jnz     .Lbad
        mov     eax, 7
        ret
.Lbad:
        mov     eax, 9
        ret
.Lother:
        lea     rcx, [rip + .Lstage2]
        jmp     rcx
.Lstage2:
        mov     eax, esi
        jmp     .Lmerge
