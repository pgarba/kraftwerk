// glibc's AArch64 _start, reduced: main in x0, then __libc_start_main.
        .text
        .globl _start
_start:
        mov     x29, #0
        mov     x30, #0
        mov     x5, x0
        ldr     x1, [sp]
        add     x2, sp, #8
        mov     x6, sp
        adrp    x0, main_impl
        add     x0, x0, :lo12:main_impl
        mov     x3, #0
        mov     x4, #0
        bl      libc_start
        brk     #0
libc_start:
        b       libc_start
main_impl:
        mov     w0, #7
        ret
