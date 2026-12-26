        .arch armv8-a
        .text
// All take x0 = input buffer, x1 = table base (0x40000000, unmapped).
// The input byte at buf[0] is the tainted index.

        .globl unbounded
unbounded:                             // table[idx] with no bounds check
        ldr     x2, [x0]
        ldr     x3, [x1, x2, lsl #3]
        ret

        .globl bounded
bounded:                               // a compare on the index runs first
        ldr     x2, [x0]
        cmp     x2, #0x100
        b.hs    1f
        ldr     x3, [x1, x2, lsl #3]
1:      ret

        .globl viaarith                // the index flows through arithmetic
viaarith:
        ldr     x2, [x0]
        add     x2, x2, #1
        lsl     x2, x2, #2
        ldr     x3, [x1, x2]
        ret

        .globl viamem                  // the index round-trips through the stack
viamem:
        ldr     x2, [x0]
        str     x2, [sp, #-16]!
        ldr     x4, [sp], #16
        ldr     x3, [x1, x4, lsl #3]
        ret

        .globl notaint                 // reads a fixed slot; address not tainted
notaint:
        ldr     x3, [x1]
        ret
