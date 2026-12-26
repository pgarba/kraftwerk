        .arch armv8-a
        .text
        .globl setup
setup:                               // setup(ctx): fill ctx, then tail-call handler
        bti     c
        mov     w1, #0x11
        str     w1, [x0, #432]       // ctx->field (the fat-context field at +432)
        b       handler
        .globl handler
handler:                             // reads ctx->field, indexes an unmapped base
        bti     c
        ldr     w2, [x0, #432]
        movz    x3, #0x4000, lsl #16 // base 0x40000000 (unmapped)
        ldr     x4, [x3, x2, lsl #3] // fault addr = base + field*8
        ret
