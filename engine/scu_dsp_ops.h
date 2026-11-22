#ifndef SATURNLLR_SCU_DSP_OPS_H
#define SATURNLLR_SCU_DSP_OPS_H

#include "scu_dsp.h"

#define SCU_DSP_MASK48 UINT64_C(0xffffffffffff)

static inline int64_t scu_dsp_signed(uint32_t value, unsigned bits)
{
    const uint32_t sign = UINT32_C(1) << (bits - 1);
    return (int64_t)((value & (sign | (sign - 1))) ^ sign) - sign;
}

static inline void scu_dsp_count(SaturnScuDsp *dsp, unsigned bank)
{
    dsp->counters[bank] = (dsp->counters[bank] + 1) & 63;
}

static inline uint32_t scu_dsp_load(SaturnScuDsp *dsp, unsigned source)
{
    const unsigned bank = source & 3;
    const uint32_t value = dsp->data[bank * 64 + dsp->counters[bank]];
    if (source & 4)
        scu_dsp_count(dsp, bank);
    return value;
}

static inline bool scu_dsp_store(SaturnScuDsp *dsp, unsigned destination, uint32_t value)
{
    if (destination < 4) {
        dsp->data[destination * 64 + dsp->counters[destination]] = value;
        scu_dsp_count(dsp, destination);
    } else {
        switch (destination) {
        case 4: dsp->rx = value; break;
        case 5: dsp->product = (uint64_t)scu_dsp_signed(value, 32) & SCU_DSP_MASK48; break;
        case 6: dsp->read_address = value; break;
        case 7: dsp->write_address = value; break;
        case 10: dsp->loops = (uint16_t)(value & 0xfff); break;
        case 11: dsp->top = (uint8_t)value; break;
        case 12: case 13: case 14: case 15: dsp->counters[destination - 12] = (uint8_t)(value & 63); break;
        default: return false;
        }
    }
    return true;
}

static inline bool scu_dsp_condition(const SaturnScuDsp *dsp, unsigned condition)
{
    unsigned flags = 0;
    if (condition & 1) flags |= SCU_DSP_ZERO;
    if (condition & 2) flags |= SCU_DSP_SIGN;
    if (condition & 4) flags |= SCU_DSP_CARRY;
    if (condition & 8) flags |= SCU_DSP_TRANSFER;
    return ((dsp->flags & flags) != 0) == ((condition & 0x20) != 0);
}

static inline void scu_dsp_jump(SaturnScuDsp *dsp, uint8_t destination)
{
    dsp->delayed = true;
    dsp->delay_pc = dsp->pc;
    dsp->pc = destination;
}

static inline bool scu_dsp_alu(SaturnScuDsp *dsp, unsigned op)
{
    const uint32_t a = (uint32_t)dsp->accumulator, p = (uint32_t)dsp->product;
    uint64_t value;
    uint32_t flags = dsp->flags & ~(uint32_t)(SCU_DSP_SIGN | SCU_DSP_ZERO | SCU_DSP_CARRY);
    uint64_t sign = UINT32_C(0x80000000);
    bool carry = false;
    switch (op) {
    case 0: dsp->result = dsp->accumulator; return true;
    case 1: value = a & p; break;
    case 2: value = a | p; break;
    case 3: value = a ^ p; break;
    case 4:
    case 5:
    case 6: {
        sign = op == 6 ? UINT64_C(1) << 47 : sign;
        const uint64_t lhs = dsp->accumulator & (2 * sign - 1);
        const uint64_t rhs = dsp->product & (2 * sign - 1);
        value = op == 5 ? lhs - rhs : lhs + rhs;
        carry = (value & (2 * sign)) != 0;
        value &= 2 * sign - 1;
        const bool overflow = ((value ^ lhs) & (op == 5 ? lhs ^ rhs : value ^ rhs) & sign) != 0;
        if (overflow)
            flags |= SCU_DSP_OVERFLOW;
        break;
    }
    case 8: value = (a >> 1) | (a & sign); carry = (a & 1) != 0; break;
    case 9: value = (a >> 1) | (a << 31); carry = (a & 1) != 0; break;
    case 10: value = a << 1; carry = (a & sign) != 0; break;
    case 11: value = (a << 1) | (a >> 31); carry = (a & sign) != 0; break;
    case 15: value = (a << 8) | (a >> 24); carry = (a & 0x01000000) != 0; break;
    default: return false;
    }
    if (!value) flags |= SCU_DSP_ZERO;
    if (value & sign) flags |= SCU_DSP_SIGN;
    if (carry) flags |= SCU_DSP_CARRY;
    dsp->flags = flags;
    dsp->result = op == 6 ? value : (dsp->accumulator & UINT64_C(0xffff00000000)) | value;
    return true;
}

static inline bool scu_dsp_operation(SaturnScuDsp *dsp, uint32_t word)
{
    if (!scu_dsp_alu(dsp, (word >> 26) & 15))
        return false;
    const unsigned xp = (word >> 23) & 3, yp = (word >> 17) & 3;
    const bool new_x = (word & (1u << 25)) != 0, new_y = (word & (1u << 19)) != 0;
    const unsigned xs = (word >> 20) & 7, ys = (word >> 14) & 7;
    const uint32_t x = dsp->data[(xs & 3) * 64 + dsp->counters[xs & 3]];
    const uint32_t y = dsp->data[(ys & 3) * 64 + dsp->counters[ys & 3]];
    if (new_x) dsp->rx = x;
    if (new_y) dsp->ry = y;
    if (xp == 2) dsp->product = dsp->multiply;
    if (xp == 3) dsp->product = (uint64_t)scu_dsp_signed(x, 32) & SCU_DSP_MASK48;
    if (yp == 1) dsp->accumulator = 0;
    if (yp == 2) dsp->accumulator = dsp->result;
    if (yp == 3) dsp->accumulator = (uint64_t)scu_dsp_signed(y, 32) & SCU_DSP_MASK48;
    const bool increment_x = (xs & 4) && (new_x || xp == 3);
    const bool increment_y = (ys & 4) && (new_y || yp == 3);
    if (increment_x)
        scu_dsp_count(dsp, xs & 3);
    if (increment_y && (!increment_x || (xs & 3) != (ys & 3)))
        scu_dsp_count(dsp, ys & 3);
    const unsigned mode = (word >> 12) & 3, destination = (word >> 8) & 15, source = word & 15;
    bool valid = true;
    if (mode == 1) {
        valid = scu_dsp_store(dsp, destination, (uint32_t)scu_dsp_signed(word, 8));
    } else if (mode == 3) {
        if (source < 8)
            valid = scu_dsp_store(dsp, destination, scu_dsp_load(dsp, source));
        else if (source == 9 || source == 10)
            valid = scu_dsp_store(dsp, destination, (uint32_t)(dsp->result >> (source == 9 ? 0 : 16)));
        else
            return false;
    } else if (mode == 2) {
        return false;
    }
    if (new_x || new_y || (mode && destination == 4))
        dsp->multiply = (uint64_t)(scu_dsp_signed(dsp->rx, 32) * scu_dsp_signed(dsp->ry, 32)) & SCU_DSP_MASK48;
    return valid;
}

static inline bool scu_dsp_start_dma(SaturnScuDsp *dsp, uint32_t word)
{
    if (dsp->dma_count)
        return false;
    const bool from_memory = (word & 0x2000) != 0;
    if (from_memory && (word & 15) >= 8)
        return false;
    dsp->dma_bank = (word >> 8) & 7;
    dsp->dma_write = (word & 0x1000) != 0;
    if (dsp->dma_bank > (dsp->dma_write ? 3u : 4u))
        return false;
    dsp->dma_count = from_memory ? scu_dsp_load(dsp, word & 7) & 0xff : word & 0xff;
    if (!dsp->dma_count)
        return true;
    dsp->dma_hold = (word & 0x4000) != 0;
    dsp->dma_program_index = 0;
    dsp->dma_address = ((dsp->dma_write ? dsp->write_address : dsp->read_address) << 2) & 0x07ffffff;
    const unsigned add = (word >> 15) & 7;
    dsp->dma_add = add ? (1u << add) : 0;
    if (!dsp->dma_write && dsp->dma_address >= 0x05a00000 && dsp->dma_address < 0x05fe0000)
        dsp->dma_add = 4;
    else if (dsp->dma_address >= 0x06000000)
        dsp->dma_add = (add & 2) * 2;
    dsp->dma_deadline = dsp->deadline + 8;
    dsp->flags |= SCU_DSP_TRANSFER;
    return true;
}

static inline bool saturn_scu_dsp_execute(SaturnScuDsp *dsp, uint32_t word)
{
    if ((word >> 30) == 0)
        return scu_dsp_operation(dsp, word);
    if ((word >> 30) == 2) {
        const bool conditional = (word & 0x02000000) != 0;
        if (conditional && !scu_dsp_condition(dsp, (word >> 19) & 63))
            return true;
        const unsigned destination = (word >> 26) & 15;
        const uint32_t value = (uint32_t)scu_dsp_signed(word, conditional ? 19 : 25);
        if (destination == 12) {
            dsp->top = dsp->pc;
            scu_dsp_jump(dsp, (uint8_t)value);
        } else {
            if (destination >= 11 || !scu_dsp_store(dsp, destination, value))
                return false;
            if (destination == 4)
                dsp->multiply = (uint64_t)(scu_dsp_signed(dsp->rx, 32) * scu_dsp_signed(dsp->ry, 32)) & SCU_DSP_MASK48;
        }
        return true;
    }
    const unsigned condition = (word >> 19) & 127;
    switch (word >> 28) {
    case 12:
        return scu_dsp_start_dma(dsp, word);
    case 13:
        if (!condition || scu_dsp_condition(dsp, condition))
            scu_dsp_jump(dsp, (uint8_t)word);
        return true;
    case 14:
        if (dsp->loops) {
            --dsp->loops;
            scu_dsp_jump(dsp, (word & 0x08000000) ? dsp->executed_pc : dsp->top);
        }
        return true;
    case 15:
        if (word & 0x08000000) {
            dsp->flags |= SCU_DSP_END;
            dsp->end_irq = true;
        }
        dsp->flags &= ~(uint32_t)SCU_DSP_EXEC;
        return true;
    default:
        return false;
    }
}

enum { SCU_DSP_CLOCKS = 2 };

static inline bool scu_dsp_executing(const SaturnScuDsp *dsp)
{
    return ((dsp->flags & SCU_DSP_EXEC) && !dsp->paused) || dsp->single_step;
}

static inline uint8_t scu_dsp_program_pc(const SaturnScuDsp *dsp)
{
    return dsp->delayed ? dsp->delay_pc : dsp->pc;
}

static inline bool scu_dsp_needs_dma_bank(const SaturnScuDsp *dsp, uint32_t word)
{
    if ((word >> 28) == 12)
        return true;
    const unsigned bank = dsp->dma_bank;
    if (bank >= 4)
        return false;
    if ((word >> 30) == 2) {
        const unsigned destination = (word >> 26) & 15;
        return destination == bank && (!(word & 0x02000000) || scu_dsp_condition(dsp, (word >> 19) & 63));
    }
    if ((word >> 30) != 0)
        return false;
    const bool read_x = (word & (1u << 25)) || ((word >> 23) & 3) == 3;
    const bool read_y = (word & (1u << 19)) || ((word >> 17) & 3) == 3;
    if ((read_x && ((word >> 20) & 3) == bank) || (read_y && ((word >> 14) & 3) == bank))
        return true;
    const unsigned mode = (word >> 12) & 3, destination = (word >> 8) & 15, source = word & 15;
    return ((mode == 1 || mode == 3) && (destination == bank || destination == 12 + bank)) ||
           (mode == 3 && source < 8 && (source & 3) == bank);
}

#ifdef SATURNLLR_FUNCTION_CPU
static inline bool scu_dsp_program_ready(SaturnScuDsp *dsp, uint64_t through, uint32_t word)
{
    if (dsp->deadline > through)
        return false;
    if (dsp->dma_count && scu_dsp_needs_dma_bank(dsp, word)) {
        dsp->deadline = dsp->dma_deadline;
        return false;
    }
    return true;
}

static inline bool scu_dsp_program_step(SaturnScuDsp *dsp, uint8_t pc, uint32_t word)
{
    dsp->executed_pc = pc;
    if (!dsp->delayed)
        ++dsp->pc;
    dsp->delayed = false;
    if (!saturn_scu_dsp_execute(dsp, word))
        return false;
    ++dsp->native_steps;
    dsp->single_step = false;
    dsp->deadline = scu_dsp_executing(dsp) ? dsp->deadline + SCU_DSP_CLOCKS : 0;
    return true;
}
#endif

#endif
