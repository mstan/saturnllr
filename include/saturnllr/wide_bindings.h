/* Included by a program's generated table, between the function generator's macros and the program.
 * SATURN_WIDE_SITE(pc) is zero or an index to saturn_wide_sites, and SATURN_WIDE_KEY(pc) its key register. The compiler knows every pc, so nothing is left
 * of these tests outside the listed instructions. A site is given the values it needs, never the address of the
 * registers: those must stay free to live in the host's, or the whole function becomes slower. */
#include "saturnllr/wide_sites.h"

#define SATURN_WIDE_HERE SATURN_WIDE_SITE(op_pc - pc_bias)
#define SATURN_WIDE_OBJECT regs.r[SATURN_WIDE_KEY(op_pc - pc_bias)]

#undef sh2_op_t
#define sh2_op_t(c, v) do { \
    bool wide_t = (v); \
    if (SATURN_WIDE_HERE) \
        wide_t = saturn_wide_test(context, &saturn_wide_sites[SATURN_WIDE_HERE], regs.r[rn], regs.r[rm], wide_t); \
    regs.sr = (regs.sr & ~1u) | (wide_t ? 1u : 0u); \
} while (0)

#undef sh2_op_register
#define sh2_op_register(c, i, v) do { \
    regs.r[i] = (v); \
    if (SATURN_WIDE_HERE) \
        regs.r[i] = saturn_wide_value(context, &saturn_wide_sites[SATURN_WIDE_HERE], SATURN_WIDE_OBJECT, regs.r[i]); \
} while (0)

#undef sh2_op_mov_l_pc
#define sh2_op_mov_l_pc(c, i, d) do { \
    sh2_op_load(c, i, (literal_pc & ~3u) + (d), 4); \
    if (SATURN_WIDE_HERE) \
        regs.r[i] = saturn_wide_value(context, &saturn_wide_sites[SATURN_WIDE_HERE], SATURN_WIDE_OBJECT, regs.r[i]); \
} while (0)

#undef sh2_op_mov_w_pc
#define sh2_op_mov_w_pc(c, i, d) do { \
    sh2_op_load(c, i, literal_pc + (d), 2); \
    if (SATURN_WIDE_HERE) \
        regs.r[i] = saturn_wide_value(context, &saturn_wide_sites[SATURN_WIDE_HERE], SATURN_WIDE_OBJECT, regs.r[i]); \
} while (0)

#undef sh2_op_control
#define sh2_op_control(c, d, v) do { \
    *(d) = (v); \
    if (SATURN_WIDE_HERE) \
        *(d) = saturn_wide_value(context, &saturn_wide_sites[SATURN_WIDE_HERE], SATURN_WIDE_OBJECT, *(d)); \
} while (0)
