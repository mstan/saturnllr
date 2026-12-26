#ifndef SATURNLLR_FUNCTION_PATTERNS_H
#define SATURNLLR_FUNCTION_PATTERNS_H

#include "sh2_recomp/decode.h"

/* The code that the function compiler takes as a whole, for the interpreter to take the same way. */

typedef struct {
    unsigned address, size; /* The register that holds the address, and the bytes read there. */
    uint32_t mask;
    bool wait_while_zero;
} Sh2IdlePoll;

static inline Sh2Instruction sh2_pattern_instruction(const uint8_t *code, uint32_t at)
{
    return sh2_decode((uint16_t)((uint16_t)code[at] << 8 | code[at + 1]));
}

/* Whether the conditional branch at code + branch closes a loop from code that only waits for a value to change. */
static inline bool sh2_function_idle_poll(const uint8_t *code, uint32_t branch, Sh2IdlePoll *poll)
{
    if (branch != 4 && branch != 6)
        return false;
    const Sh2Instruction end = sh2_pattern_instruction(code, branch), load = sh2_pattern_instruction(code, 0);
    if (end.opcode != SH2_OP_BT && end.opcode != SH2_OP_BF && end.opcode != SH2_OP_BT_S && end.opcode != SH2_OP_BF_S)
        return false;
    poll->size = load.opcode == SH2_OP_MOV_B_LOAD ? 1 : load.opcode == SH2_OP_MOV_W_LOAD ? 2 : 0;
    if (!poll->size || load.rn == load.rm)
        return false;
    poll->address = load.rm;
    poll->mask = poll->size == 1 ? UINT32_C(0xff) : UINT32_C(0xffff);
    if (branch == 6) {
        const Sh2Instruction narrow = sh2_pattern_instruction(code, 2);
        if (narrow.opcode == SH2_OP_AND_IMM && load.rn == 0)
            poll->mask &= (uint32_t)narrow.immediate;
        else if (narrow.opcode != (poll->size == 1 ? SH2_OP_EXTU_B : SH2_OP_EXTU_W) || narrow.rm != load.rn || narrow.rn != load.rn)
            return false;
    }
    const Sh2Instruction test = sh2_pattern_instruction(code, branch - 2);
    if (test.opcode == SH2_OP_TST_IMM && load.rn == 0)
        poll->mask &= (uint32_t)test.immediate;
    else if (test.opcode != SH2_OP_TST_REG || test.rn != load.rn || test.rm != load.rn)
        return false;
    if (end.delayed) {
        const Sh2Instruction slot = sh2_pattern_instruction(code, branch + 2);
        if (slot.opcode != SH2_OP_NOP && (slot.opcode != SH2_OP_MOV_IMM || slot.rn != load.rn))
            return false;
    }
    poll->wait_while_zero = end.opcode == SH2_OP_BT || end.opcode == SH2_OP_BT_S;
    return poll->mask != 0;
}

enum { SH2_BYTE_COPY_BYTES = 20 };

/* r4 = destination, r5 = source, r6 = count. Both pointers advance; the return's delay slot is a NOP. */
static inline bool sh2_function_byte_copy(const uint8_t *code)
{
    static const uint8_t copy[SH2_BYTE_COPY_BYTES] = {
        0x61, 0x43, 0x60, 0x53, 0x62, 0x63, 0x63, 0x04, 0x21, 0x30, 0x42, 0x10, 0x8f, 0xfb, 0x71, 0x01, 0x00, 0x0b, 0x00, 0x09
    };
    for (unsigned i = 0; i < SH2_BYTE_COPY_BYTES; ++i)
        if (code[i] != copy[i])
            return false;
    return true;
}

#endif
