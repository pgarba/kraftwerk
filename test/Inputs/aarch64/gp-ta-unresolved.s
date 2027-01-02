// A synthetic GlobalPlatform / QSEE-style trusted application whose framework
// dispatch is *unresolved*: the dispatcher reaches the handler table through a
// pointer it is handed (x0), not through a constant address, so the store
// analysis cannot tie the blr to a target. The handlers are therefore neither
// discovered functions (reached only indirectly, no static pointer to them)
// nor targets of resolved indirect dispatch -- the situation on a real stripped
// TA, where the ops table is filled by cmnlib/GPAppLib in another module. Only
// a body-shape sweep of the code no function covers can reach them.
        .text
        .globl _start
_start:                                 // 0x210000
        adrp    x0, ops
        add     x0, x0, :lo12:ops
        bl      fw_init                 // publish the handlers through the pointer
        adrp    x0, ops
        add     x0, x0, :lo12:ops
        bl      fw_dispatch             // call through the pointer
        ret

        .balign 256
fw_init:                                // 0x210100: x0 = ops table (a parameter)
        adrp    x1, ta_invoke
        add     x1, x1, :lo12:ta_invoke
        str     x1, [x0]
        adrp    x1, ta_open
        add     x1, x1, :lo12:ta_open
        str     x1, [x0, #8]
        ret

        .balign 256
fw_dispatch:                            // 0x210200: x0 = ops table (a parameter)
        stp     x29, x30, [sp, #-16]!
        mov     x19, x0                 // the table pointer: unknown to the analysis
        mov     w1, #1                  // commandID
        mov     w2, #0x21               // paramTypes
        adrp    x3, params
        add     x3, x3, :lo12:params    // params
        ldr     x9, [x19]
        blr     x9                      // -> ta_invoke, through a parameter pointer
        mov     w0, #0x21               // paramTypes for open
        adrp    x1, params
        add     x1, x1, :lo12:params
        adrp    x2, ctxslot
        add     x2, x2, :lo12:ctxslot
        ldr     x9, [x19, #8]
        blr     x9                      // -> ta_open, through a parameter pointer
        ldp     x29, x30, [sp], #16
        ret

        .balign 256
ta_invoke:                              // 0x210300: TA_InvokeCommandEntryPoint
        // x0=ctx, w1=commandID, w2=paramTypes, x3=params
        ubfx    w8, w2, #0, #4
        ubfx    w9, w2, #4, #4
        ubfx    w10, w2, #8, #4
        ldr     x11, [x3]
        ldr     w12, [x3, #8]
        ldr     x13, [x3, #16]
        cmp     w1, #1
        b.eq    1f
        cmp     w1, #2
        b.eq    2f
        mov     w0, #0
        ret
1:      add     w12, w12, w8
        str     w12, [x11]
        mov     w0, #0
        ret
2:      str     x11, [x13]
        mov     w0, w9
        ret

        .balign 256
ta_open:                                // 0x210400: TA_OpenSessionEntryPoint
        // w0=paramTypes, x1=params, x2=&sessionCtx
        ubfx    w8, w0, #0, #4
        ubfx    w9, w0, #4, #4
        ldr     x10, [x1]
        ldr     w11, [x1, #8]
        ldr     x12, [x1, #16]
        add     w0, w11, w8
        str     x10, [x2]
        ret

        .balign 256
worker:                                 // 0x210500: an ordinary leaf, not an entry
        mov     w0, #0xa
        ret

        .bss
        .balign 8
ops:    .zero   64
params: .zero   64
ctxslot:.zero   8
