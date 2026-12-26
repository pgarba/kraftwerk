        .arch armv8-a
        .text
        .globl parse
parse:
        bti     c
        ldrb    w1, [x0]              // index from the input's first byte
        movz    x2, #0x4000, lsl #16  // base 0x40000000 (unmapped)
        ldr     x3, [x2, x1, lsl #3]  // fault addr = base + index*8 -> input-derived
        ret
        .globl crashfixed
crashfixed:
        bti     c
        movz    x2, #0
        ldr     x0, [x2]              // always deref 0 -> fixed DoS
        ret
