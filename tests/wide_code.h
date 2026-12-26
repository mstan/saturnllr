#ifndef WIDE_CODE_H
#define WIDE_CODE_H

#include <stdint.h>

/* One instruction of every kind that tests/wide_title.json widens. The generator compiles it and the test installs it. */
enum { WIDE_CODE = 0x06010000, WIDE_PATCHED = WIDE_CODE + 0x1a, WIDE_PATCH = 0x6413, WIDE_ASK = WIDE_CODE + 0x48 };
static const uint16_t wide_code[] = {
    0x6413,         // 00 mov r1,r4
    0x3423, 0x0829, // 02 cmp/ge r2,r4; movt r8
    0x3347, 0x0929, // 06 cmp/gt r4,r3; movt r9
    0x4111, 0x0a29, // 0a cmp/pz r1; movt r10
    0x4111, 0x0029, // 0e cmp/pz r1, where the title expects other code; movt r0
    0xdb0b, 0xdc0b, // 12 mov.l 00016000,r11; mov.l 00011e39,r12
    0x9d11,         // 16 mov.w 015f,r13
    0x667f,         // 18 exts.w r7,r6
    0x6473,         // 1a mov r7,r4, which the test patches to mov r1,r4 and back
    0x73ff, 0x750c, // 1c add #-1,r3; add #12,r5
    0x4129, 0x1e15, // 20 shlr16 r1; mov.l r1,@(20,r14)
    0x672b, 0x1e76, // 24 neg r2,r7; mov.l r7,@(24,r14)
    0x6123, 0x1e17, // 28 mov r2,r1; mov.l r1,@(28,r14)
    0x6123, 0x1e18, // 2c mov r2,r1; mov.l r1,@(32,r14)
    0xc601, 0x1e09, // 30 mov.l @(4,gbr),r0, the BIOS's first stack; mov.l r0,@(36,r14)
    0x0029, 0x0009, // 34 movt r0; nop
    0x000b, 0x0009, // 38 rts; nop
    0x015f, 0x0009, // 3c
    0x0001, 0x6000, 0x0001, 0x1e39,
    /* Ask the SMPC r3 times, and count in r5 how often it is not done yet. */
    0xe001, 0x2100, 0x2270, // 48 mov #1,r0; mov.b r0,@r1; mov.b r7,@r2
    0x6010, 0xc801,         // 4e mov.b @r1,r0; tst #1,r0
    0x8ffc, 0x7501,         // 52 bf/s 4e; add #1,r5
    0x4310, 0x8bf6,         // 56 dt r3; bf 48
    0x1e55, 0x000b, 0x0009  // 5a mov.l r5,@(20,r14); rts; nop
};

#endif
