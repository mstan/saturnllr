#ifndef FUNCTION_FALLBACK_CODE_H
#define FUNCTION_FALLBACK_CODE_H

#include <stdint.h>

/* Guest code for the write tests. The generator compiles both images and the test
   installs the same words, so native and interpreted execution share one source.
   Registers carry every address. A patch stores r0 at r2, in B usually over the
   MOV #1,r10 that B executes next, which makes a stale instruction visible in r10. */
enum {
    CODE_A = 0x06010000, CODE_B = 0x06012000, OVERLAY = 0x06014000, CODE_L = 0x06016000, CODE_M = 0x0601a000,

    A_PATCH = CODE_A, A_PATCH_UNDO = CODE_A + 0x04, A_CALLS = CODE_A + 0x0a, A_CALLS_UNDO = CODE_A + 0x1e,
    A_PING = CODE_A + 0x32, A_RELEASE = CODE_A + 0x3e, A_WAIT = CODE_A + 0x4c, A_JUMP = CODE_A + 0x5a,
    A_HANDLER = CODE_A + 0x5e, A_DMA = CODE_A + 0x68, A_LEAF = CODE_A + 0x78,
    A_ESCAPE = CODE_A + 0x7c, A_DMAC_HANDLER = CODE_A + 0x82, A_LOAD = CODE_A + 0x8c,

    B_LEAF = CODE_B, B_CALL = CODE_B + 0x06, B_TAIL_CALL = CODE_B + 0x14, B_JUMP = CODE_B + 0x22,
    B_PONG = CODE_B + 0x26, B_WAIT = CODE_B + 0x2a, B_IRQ_WAIT = CODE_B + 0x38, B_DMA = CODE_B + 0x4a,
    B_SELF = CODE_B + 0x5c, B_SLOT = CODE_B + 0x64, B_OUT = CODE_B + 0x72, B_DMAC = CODE_B + 0x76,
    B_DSP = CODE_B + 0x8c, B_DMAC_IRQ = CODE_B + 0xc2, B_DMAC_HANDLER = CODE_B + 0xe8,

    B_CALL_NEXT = B_CALL + 6, B_TAIL_CALL_NEXT = B_TAIL_CALL + 6, B_WAIT_NEXT = B_WAIT + 8,
    B_IRQ_WAIT_NEXT = B_IRQ_WAIT + 12, B_DMA_NEXT = B_DMA + 12, B_SELF_NEXT = B_SELF + 2,
    B_SLOT_NEXT = B_SLOT + 6, B_DMAC_NEXT = B_DMAC + 16, B_DSP_NEXT = B_DSP + 48,
    B_DMAC_IRQ_NEXT = B_DMAC_IRQ + 32,
    B_OUT_TARGET = B_OUT + 0x802,

    X_CALL = OVERLAY + 0x06, X_CALL_NEXT = X_CALL + 6, X_WAIT = OVERLAY + 0x14, Y_ONLY = OVERLAY + 0x08,

    L_ENTRY = CODE_L, L_SELF = CODE_L + 0x0a, L_BYTE = CODE_L + 0x12, L_WAIT = CODE_L + 0x20, L_DMA = CODE_L + 0x2e,
    L_DMAC = CODE_L + 0x40, L_CALL = CODE_L + 0x56, L_SLOT = CODE_L + 0x64,
    L_SELF_NEXT = L_SELF + 2, L_BYTE_NEXT = L_BYTE + 4, L_WAIT_NEXT = L_WAIT + 8, L_DMA_NEXT = L_DMA + 12,
    L_DMAC_NEXT = L_DMAC + 16, L_CALL_NEXT = L_CALL + 6, L_SLOT_NEXT = L_SLOT + 2
};

static const uint16_t code_a[] = {
    0x000b, 0x2201,                                 // patch: rts; mov.w r0,@r2
    0x2201, 0x000b, 0x2231,                         // patch_undo: mov.w r0,@r2; rts; mov.w r3,@r2
    0x4f22, 0x440b, 0x0009,                         // calls: sts.l pr,@-r15; jsr @r4; nop
    0x2201, 0x7801, 0x440b, 0x0009,                 //   mov.w r0,@r2; add #1,r8; jsr @r4; nop
    0x4f26, 0x000b, 0x0009,                         //   lds.l @r15+,pr; rts; nop
    0x4f22, 0x440b, 0x0009,                         // calls_undo: the same, but
    0x2201, 0x2231, 0x440b, 0x0009,                 //   mov.w r3,@r2 puts the word back
    0x4f26, 0x000b, 0x0009,
    0x4710, 0x8b01, 0x000b, 0x0009, 0x452b, 0x0009, // ping: dt r7; bf over rts; nop; jmp @r5; nop
    0x6152, 0x2118, 0x89fc,                         // release: mov.l @r5,r1; tst r1,r1; bt release
    0x2201, 0x2652, 0x000b, 0x0009,                 //   mov.w r0,@r2; mov.l r5,@r6; rts; nop
    0x2562, 0x6162, 0x2118, 0x89fc,                 // wait: mov.l r6,@r5; mov.l @r6,r1; tst r1,r1; bt -6
    0xea01, 0x000b, 0x0009,                         //   mov #1,r10; rts; nop
    0x442b, 0x0009,                                 // jump: jmp @r4; nop
    0x2201, 0x2662, 0x1f91, 0x002b, 0x0009,         // handler: mov.w r0,@r2; mov.l r6,@r6; mov.l r9,@(4,r15); rte; nop
    0x1810, 0x1821, 0x1832, 0x1853, 0x1875, 0x1864, // dma: fill SCU level 0 at r8 from r1,r2,r3,r5,r7; r6 starts it
    0x000b, 0x0009,                                 //   rts; nop
    0x000b, 0x0009,                                 // leaf: rts; nop
    0x472a, 0x000b, 0x2201,                         // escape: lds r7,pr; rts; mov.w r0,@r2
    0x22c1, 0x18d3, 0x2422, 0x002b, 0x0009,         // dmac_handler: mov.w r12,@r2, then as in B
    0x4f22, 0x65d6, 0x2558, 0x890d,                 // load: read source r5 at r13 until zero,
    0x62d6, 0x66d6, 0x67d6,                         //   then target r2, bytes r6 and callee r7
    0x6154, 0x2210, 0x7201, 0x4610, 0x8bfa,         //   copy byte by byte
    0x470b, 0x0009, 0x4808, 0x389c, 0xafef, 0x0009, //   jsr @r7; nop; r8 = 4 * r8 + r9; again
    0x4f26, 0x000b, 0x0009
};
static const uint32_t entries_a[] = {A_PATCH, A_PATCH_UNDO, A_CALLS, A_CALLS_UNDO, A_PING, A_RELEASE, A_WAIT,
                                     A_JUMP, A_HANDLER, A_DMA, A_LEAF, A_ESCAPE, A_DMAC_HANDLER, A_LOAD};

static const uint16_t code_b[] = {
    0xe901, 0x000b, 0x0009,                         // leaf: mov #1,r9; rts; nop
    0x4f22, 0x440b, 0x0009, 0xea01,                 // call: sts.l pr,@-r15; jsr @r4; nop; mov #1,r10
    0x4f26, 0x000b, 0x0009,                         //   lds.l @r15+,pr; rts; nop
    0x4f22, 0xb004, 0x0009, 0xea01,                 // tail_call: the same, with bsr jump
    0x4f26, 0x000b, 0x0009,
    0x442b, 0x0009,                                 // jump: jmp @r4; nop
    0x462b, 0x0009,                                 // pong: jmp @r6; nop
    0x2562, 0x6162, 0x2118, 0x89fc,                 // wait: as in A
    0xea01, 0x000b, 0x0009,
    0x482e, 0x470e,                                 // irq_wait: ldc r8,vbr; ldc r7,sr; then wait
    0x2562, 0x6162, 0x2118, 0x89fc,
    0xea01, 0x000b, 0x0009,
    0x1810, 0x1821, 0x1832, 0x1853, 0x1875, 0x1864, // dma: as in A, then
    0xea01, 0x000b, 0x0009,                         //   mov #1,r10; rts; nop
    0x2201, 0xea01, 0x000b, 0x0009,                 // self: mov.w r0,@r2; mov #1,r10; rts; nop
    0x4f22, 0x440b, 0x2201, 0xea01,                 // slot: call, with mov.w r0,@r2 in the slot
    0x4f26, 0x000b, 0x0009,
    0xa3ff, 0x0009,                                 // out: bra past the image; nop
    0x1810, 0x1821, 0x1832, 0x1853, 0x2672,         // dmac: fill channel 0 at r8; mov.l r7,@r6 enables it
    0x6021, 0x3090, 0x8bfc,                         //   mov.w @r2,r0; cmp/eq r9,r0; bf until patched
    0xea01, 0x000b, 0x0009,
    0x1870, 0x1811, 0x1821, 0x1831, 0x1853, 0x1860, // dsp: load r1,r2,r3 and the data r5 at r8, start with r6
    0x5080, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009, //   mov.l @r8,r0 schedules it; the nops let it finish
    0x0009, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009,
    0x0009, 0x0009, 0x0009, 0x0009, 0x0009, 0x5080, //   and the next read runs its transfer
    0xea01, 0x000b, 0x0009,
    0x4a2e, 0x4b0e, 0x6083, 0x70b1, 0x70b1, 0x2091, // dmac_irq: ldc r10,vbr; ldc r11,sr; mov.w r9 to IPRA
    0xe043, 0x1808,                                 //   vector 0x43 for channel 0
    0x1810, 0x1821, 0x1832, 0x1853, 0x2672,         //   as in dmac, then
    0x6142, 0x2118, 0x89fc,                         //   mov.l @r4,r1; tst r1,r1; bt until handled
    0xea01, 0x000b, 0x0009,
    0x18d3, 0x2422, 0x002b, 0x0009                  // dmac_handler: mov.l r13 to CHCR0; mov.l r2,@r4; rte; nop
};
static const uint32_t entries_b[] = {B_LEAF, B_CALL, B_TAIL_CALL, B_JUMP, B_PONG, B_WAIT, B_IRQ_WAIT, B_DMA,
                                     B_SELF, B_SLOT, B_OUT, B_DMAC, B_DSP, B_DMAC_IRQ, B_DMAC_HANDLER};

/* Two programs for one address. They share an entry, and each has one inside the other's code. */
static const uint16_t code_x[] = {
    0xe901, 0x000b, 0x0009,                         // mov #1,r9; rts; nop
    0x4f22, 0x440b, 0x0009, 0xea01,                 // call: as in B
    0x4f26, 0x000b, 0x0009,
    0x2562, 0x6162, 0x2118, 0x89fc,                 // wait: as in A
    0xea01, 0x000b, 0x0009, 0x0009
};
static const uint16_t code_y[] = {
    0xe902, 0x000b, 0x0009, 0x0009,                 // mov #2,r9; rts; nop
    0xe903, 0x000b, 0xea02,                         // only: mov #3,r9; rts; mov #2,r10 (where call returns)
    0x4f26, 0x000b, 0x0009,                         //   the rest of call
    0x0009, 0x0009, 0x0009, 0x0009,                 // over wait's loop
    0xea02, 0x000b, 0x0009, 0x0009
};
/* What B does, with every word that is patched declared to change. */
static const uint16_t code_l[] = {
    0x0009, 0x0009, 0x7a01, 0x000b, 0x0009,         // entry: LIVE nop, rts or shar r10; nop; add #1,r10; rts; nop
    0x2201, 0xea01, 0x000b, 0x0009,                 // self: mov.w r0,@r2; LIVE; rts; nop
    0x0018, 0x2200, 0x8b01, 0x000b, 0xea01,         // byte: sett; mov.b r0,@r2; LIVE bf or bt over the return; rts; mov #1,r10
    0x000b, 0xea02,                                 //   rts; mov #2,r10
    0x2562, 0x6162, 0x2118, 0x89fc,                 // wait: as in A
    0xea01, 0x000b, 0x0009,                         //   LIVE; rts; nop
    0x1810, 0x1821, 0x1832, 0x1853, 0x1875, 0x1864, // dma: as in B
    0xea01, 0x000b, 0x0009,                         //   LIVE; rts; nop
    0x1810, 0x1821, 0x1832, 0x1853, 0x2672,         // dmac: as in B
    0x6021, 0x3090, 0x8bfc,
    0xea01, 0x000b, 0x0009,                         //   LIVE; rts; nop
    0x4f22, 0x440b, 0x0009, 0xea01,                 // call: as in B, then LIVE
    0x4f26, 0x000b, 0x0009,
    0x000b, 0xea01                                  // slot: rts; LIVE
};
/* Work that is done alike however much of it is compiled: calls, a branch forward, a wait for a device, and a copy. */
static const uint16_t code_m[] = {
    0x4f22, 0x6483, 0x6593, 0xe60c,                 // 00 sts.l pr,@-r15; 02 mov r8,r4; mov r9,r5; mov #12,r6
    0xb018, 0x0009, 0xb013, 0x0009,                 // 08 bsr 3c; nop; bsr 36; nop
    0x61b2, 0x7101, 0x2b12,                         // 10 count one up at r11, where the other SH-2 may be doing the same
    0x6073, 0xc801, 0x8900, 0x7a03,                 // 16 mov r7,r0; tst #1,r0; bt 1e; add #3,r10
    0xe001, 0x2d00, 0xe019, 0x2c00,                 // 1e mov #1,r0; mov.b r0,@r13; mov #25,r0; mov.b r0,@r12: ask the SMPC
    0x60d0, 0xc801, 0x8bfc,                         // 26 mov.b @r13,r0; tst #1,r0; bf 26
    0x4710, 0x8be8, 0x4f26, 0x000b, 0x0009,         // 2c dt r7; bf 02; lds.l @r15+,pr; rts; nop
    0x7a01, 0x000b, 0x0009,                         // 36 add #1,r10; rts; nop
    0x6143, 0x6053, 0x6263, 0x6304, 0x2130, 0x4210, // 3c the byte copy that is compiled into one
    0x8ffb, 0x7101, 0x000b, 0x0009
};
static const uint32_t entries_m[] = {CODE_M};
/* Its loops, what its branch goes to, where its calls return to, and what it calls. */
static const uint32_t entries_n[] = {CODE_M, CODE_M + 0x02, CODE_M + 0x0c, CODE_M + 0x10, CODE_M + 0x1e, CODE_M + 0x26, CODE_M + 0x36,
                                     CODE_M + 0x3c, CODE_M + 0x42};

static const uint32_t entries_l[] = {L_ENTRY, L_SELF, L_BYTE, L_WAIT, L_DMA, L_DMAC, L_CALL, L_SLOT};

static const uint32_t entries_x[] = {OVERLAY, X_CALL, X_WAIT}, entries_y[] = {OVERLAY, Y_ONLY};

#endif
