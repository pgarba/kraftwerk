// ldsmaxb on memory -128 with Rs = 1 stores 1 (signed max of the bytes);
// exits with 0 if that is what was stored. Unicorn (QEMU 5) gets narrow LDSMAX/LDSMIN
// wrong; qemu-aarch64 (newer QEMU) and the lift agree.
        .text
        .globl _start
_start:
        adr     x2, buf
        mov     w0, #0x80          // memory byte -128
        strb    w0, [x2]
        mov     w1, #1             // Rs = 1
        ldsmaxb w1, w3, [x2]       // mem = smax(-128, 1) = 1, w3 = old
        ldrb    w0, [x2]
        cmp     w0, #1
        cset    w0, ne             // 0 if the byte is 1
        mov     x8, #93            // exit

        svc     #0
        .data
buf:    .quad 0
