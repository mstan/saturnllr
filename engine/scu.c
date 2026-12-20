#include "scu.h"
#include "vdp2.h"

enum {
    SCU_BASE = 0x05fe0000, SCU_DMA_STATUS = 0x7c, SCU_VECTOR_BASE = 0x40,
    SCU_DSP_CONTROL = 0x80, SCU_DSP_PROGRAM = 0x84, SCU_DSP_DATA_ADDRESS = 0x88, SCU_DSP_DATA = 0x8c,
    DMA_START = 1, DMA_ENABLE = 1 << 8, DMA_INDIRECT = 1 << 24, DMA_SOURCE_UPDATE = 1 << 16,
    DMA_DEST_UPDATE = 1 << 8, DMA_ADDRESS_MASK = 0x07ffffff, DMA_BEAT_CLOCKS = 4,
    TIMER_ENABLE = 1, TIMER_COMPARE_LINE = 0x100, TIMER_DOT_CLOCKS = 4
};

void saturn_scu_power_on(SaturnScu *scu)
{
    *scu = (SaturnScu){.irq_mask = 0xbfff};
}

unsigned saturn_scu_interrupt(const SaturnScu *scu, uint8_t *vector)
{
    static const uint8_t level[] = {15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2};
    const uint32_t ready = scu->irq_pending & ~scu->irq_mask;
    if (ready) {
        for (unsigned index = 0; index < sizeof(level); ++index) {
            if (ready & (UINT32_C(1) << index)) {
                *vector = (uint8_t)(SCU_VECTOR_BASE + index);
                return level[index];
            }
        }
    }
    return 0;
}

void saturn_scu_ack_interrupt(SaturnScu *scu, uint8_t vector)
{
    const unsigned index = (unsigned)vector - SCU_VECTOR_BASE;
    if (index < 14)
        scu->irq_pending &= ~(UINT32_C(1) << index);
}

bool saturn_scu_read(SaturnScu *scu, uint32_t address, unsigned size, uint32_t *value)
{
    const unsigned offset = address - SCU_BASE;
    /* The SH-2 can test individual big-endian lanes of IMS and IST. */
    if (offset >= 0xa0 && offset < 0xa8 && (size == 1 || (size == 2 && !(offset & 1)))) {
        const uint32_t reg = offset < 0xa4 ? scu->irq_mask : scu->irq_pending;
        *value = (reg >> (8 * (4 - size - (offset & 3)))) & (size == 1 ? 0xffu : 0xffffu);
        return true;
    }
    if (size != 4)
        return false;
    if (offset < 0x60 && !(offset & 3) && (offset & 0x1f) <= 8) {
        *value = scu->dma_config[offset >> 5][(offset & 0x1f) >> 2];
        return true;
    }
    switch (offset) {
    case SCU_DMA_STATUS:
        *value = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (scu->dma[i].active)
                *value |= 0x10u << (4 * i);
            else if ((scu->dma_config[i][4] & DMA_ENABLE) && (scu->dma_config[i][5] & 7) != 7)
                *value |= 0x20u << (4 * i);
        }
        return true;
    case SCU_DSP_CONTROL:
#ifdef SATURNLLR_FUNCTION_CPU
        if (scu->dsp.flags & SCU_DSP_END)
            scu->dsp_event.publish_at = 0;
#endif
        *value = saturn_scu_dsp_read_control(&scu->dsp);
        return true;
    case SCU_DSP_DATA:
        if (scu->dsp.flags & SCU_DSP_EXEC)
            return false;
        *value = scu->dsp.data[scu->dsp.data_port++];
        return true;
    case 0xa0: *value = scu->irq_mask; return true;
    case 0xa4: *value = scu->irq_pending; return true;
    case 0xb8: *value = scu->refresh; return true;
    case 0xc4: *value = scu->sdram_select; return true;
    case 0xc8: *value = 4; return true;
    default: return false;
    }
}

static void update_dma_starts(SaturnScu *scu)
{
    scu->dma_start_factors = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t *config = scu->dma_config[i];
        const unsigned factor = config[5] & 7;
        if ((config[4] & DMA_ENABLE) && (factor != 7 || (config[4] & DMA_START)))
            scu->dma_start_factors |= (uint8_t)(1u << factor);
    }
}

bool saturn_scu_write(SaturnScu *scu, uint32_t address, unsigned size, uint32_t value)
{
    const uint32_t offset = address - SCU_BASE;
    if (offset >= 0xa0 && offset < 0xa8 && (size == 1 || (size == 2 && !(offset & 1)))) {
        const unsigned shift = 8 * (4 - size - (offset & 3));
        const uint32_t mask = (size == 1 ? 0xffu : 0xffffu) << shift;
        /* IST clears on zero. Preserve all other lanes, including pending requests. */
        if (offset < 0xa4)
            scu->irq_mask = ((scu->irq_mask & ~mask) | ((value << shift) & mask)) & 0xbfff;
        else
            scu->irq_pending &= ~mask | (value << shift);
        return true;
    }
    if (size != 4 || (offset & 3))
        return false;
    if (offset < 0x60) {
        const unsigned level = offset >> 5;
        const unsigned reg = (offset & 0x1f) >> 2;
        const uint32_t masks[] = {0x07ffffff, 0x07ffffff,
                                  level == 0 ? 0xfffff : 0xfff,
                                  0x107, 0x101, 0x01010107};
        if (reg >= 6)
            return false;
        if (!scu->dma[level].active) {
            scu->dma_config[level][reg] = value & masks[reg];
            if (reg >= 4)
                update_dma_starts(scu);
        }
        return true;
    }
    switch (offset) {
    case 0x60:
        for (unsigned i = 0; i < 3; ++i) {
            if (value & 1) {
                scu->dma[i].active = false;
                scu->dma_config[i][4] &= (uint32_t)~DMA_START;
            }
        }
        update_dma_starts(scu);
        return true;
    case SCU_DSP_CONTROL:
#ifdef SATURNLLR_FUNCTION_CPU
        scu->dsp_event.publish_at = 0;
#endif
        saturn_scu_dsp_write_control(&scu->dsp, value);
        return true;
    case SCU_DSP_PROGRAM:
        if (scu->dsp.flags & SCU_DSP_EXEC)
            return false;
        scu->dsp.program[scu->dsp.pc++] = value;
#ifdef SATURNLLR_FUNCTION_CPU
        scu->dsp.bound = NULL;
#endif
        return true;
    case SCU_DSP_DATA_ADDRESS:
        scu->dsp.data_port = (uint8_t)value;
        return true;
    case SCU_DSP_DATA:
        if (scu->dsp.flags & SCU_DSP_EXEC)
            return false;
        scu->dsp.data[scu->dsp.data_port++] = value;
        return true;
    case 0x90: scu->timer_compare = (uint16_t)(value & 0x3ff); return true;
    case 0x94: scu->timer_reload = (uint16_t)(value & 0x1ff); return true;
    case 0x98:
        scu->timer_mode = (uint16_t)(value & (TIMER_ENABLE | TIMER_COMPARE_LINE));
        if (!(value & TIMER_ENABLE))
            scu->timer_deadline = 0;
        return true;
    case 0xa0: scu->irq_mask = value & 0xbfff; return true;
    case 0xa4: scu->irq_pending &= value; return true;
    case 0xa8: return true; // No A-bus device is asserting an interrupt.
    case 0xb0: scu->abus_setup[0] = value; return true;
    case 0xb4: scu->abus_setup[1] = value; return true;
    case 0xb8: scu->refresh = (uint8_t)(value & 31); return true;
    case 0xc4: scu->sdram_select = (uint8_t)(value & 1); return true;
    default: return false;
    }
}

unsigned saturn_scu_advance_timers(SaturnScu *scu, uint64_t clocks, unsigned edges,
                                   unsigned line, uint64_t hblank_clock)
{
    if (!(scu->timer_mode & TIMER_ENABLE))
        return 0;
    unsigned fired = 0;
    const bool hblank = (edges & SATURN_HBLANK_IN) != 0;
    if (((edges & SATURN_VBLANK_OUT) && !scu->timer_compare) ||
        (hblank && line + 1 == scu->timer_compare))
        fired |= SCU_IRQ_TIMER0;
    if (hblank && (!scu->timer_deadline || scu->timer_deadline <= hblank_clock) &&
        (!(scu->timer_mode & TIMER_COMPARE_LINE) || (fired & SCU_IRQ_TIMER0))) {
        if (scu->timer_deadline)
            fired |= SCU_IRQ_TIMER1;
        scu->timer_deadline = hblank_clock + TIMER_DOT_CLOCKS *
                              (scu->timer_reload ? scu->timer_reload : 512);
    }
    if (scu->timer_deadline && scu->timer_deadline <= clocks) {
        fired |= SCU_IRQ_TIMER1;
        scu->timer_deadline = 0;
    }
    scu->irq_pending |= fired;
    return fired;
}

static unsigned transfer_bytes(unsigned level, uint32_t requested)
{
    const unsigned limit = level == 0 ? 0x100000 : 0x1000;
    const unsigned size = requested & (limit - 1);
    return size ? size : limit;
}

static bool transfer_dma(SaturnScuDma *dma, unsigned add, SaturnScuDmaRead read,
                         SaturnScuDmaWrite write, void *user)
{
    const unsigned step = (add & 7) ? 1u << (add & 7) : 0;
    const bool b_bus = dma->destination >= 0x05a00000 && dma->destination < 0x05fe0000;
    unsigned size = dma->bytes >= 4 ? 4 : dma->bytes >= 2 ? 2 : 1;
    uint32_t value;
    if (!read(user, dma->source, size, &value))
        return false;
    if (b_bus && size == 4) {
        if (!write(user, dma->destination, 2, value >> 16) ||
            !write(user, dma->destination + step, 2, value & 0xffff))
            return false;
        dma->destination = (dma->destination + 2 * step) & DMA_ADDRESS_MASK;
    } else {
        if (!write(user, dma->destination, size, value))
            return false;
        dma->destination = (dma->destination + step) & DMA_ADDRESS_MASK;
    }
    if (add & 0x100)
        dma->source = (dma->source + size) & DMA_ADDRESS_MASK;
    dma->bytes -= size;
    return true;
}

static bool copy_dma(SaturnScuDma *dma, unsigned add, SaturnScuDmaCopy copy, void *user)
{
    const bool b_bus = dma->destination >= 0x05a00000 && dma->destination < 0x05fe0000;
    const unsigned linear_mode = b_bus ? 1 : 2;
    if (!copy || !(add & 0x100) || (add & 7) != linear_mode ||
        ((dma->source | dma->destination | dma->bytes) & 3) ||
        !copy(user, dma->source, dma->destination, dma->bytes))
        return false;
    dma->source = (dma->source + dma->bytes) & DMA_ADDRESS_MASK;
    dma->destination = (dma->destination + dma->bytes) & DMA_ADDRESS_MASK;
    dma->bytes = 0;
    return true;
}

static void run_dma(SaturnScu *scu, uint64_t clocks, unsigned triggers,
                    SaturnScuDmaRead read, SaturnScuDmaWrite write, SaturnScuDmaCopy copy, void *user)
{
    unsigned active = 0;
    const bool start = (triggers & scu->dma_start_factors) != 0;
    for (unsigned level = 0; level < 3; ++level) {
        uint32_t *config = scu->dma_config[level];
        SaturnScuDma *dma = &scu->dma[level];
        const unsigned factor = config[5] & 7;
        if (start && !dma->active && (config[4] & DMA_ENABLE) &&
            ((factor == 7 && (config[4] & DMA_START)) || (triggers & (1u << factor)))) {
            *dma = (SaturnScuDma){
                .active = true, .source = config[0], .destination = config[1], .descriptor = config[1],
                .bytes = config[5] & DMA_INDIRECT ? 0 : transfer_bytes(level, config[2]),
                .final_descriptor = !(config[5] & DMA_INDIRECT)
            };
            config[4] &= (uint32_t)~DMA_START;
        }
        if (dma->active)
            active |= 1u << level;
    }
    if (start)
        update_dma_starts(scu);
    if (!active) {
        scu->dma_deadline = 0;
        return;
    }
    if (!scu->dma_deadline)
        scu->dma_deadline = clocks + DMA_BEAT_CLOCKS;
    for (; active && (copy || clocks >= scu->dma_deadline); scu->dma_deadline += DMA_BEAT_CLOCKS) {
        unsigned level = 0;
        while (!(active & (1u << level)))
            ++level;
        SaturnScuDma *dma = &scu->dma[level];
        uint32_t *config = scu->dma_config[level];
        bool ok;
        if (!dma->bytes) {
            uint32_t bytes, source, destination;
            ok = read(user, dma->descriptor, 4, &bytes) &&
                 read(user, dma->descriptor + 4, 4, &destination) &&
                 read(user, dma->descriptor + 8, 4, &source);
            if (ok && copy && !(source >> 31) && dma->descriptor > DMA_ADDRESS_MASK - 12)
                ok = false;
            if (ok) {
                dma->source = source & DMA_ADDRESS_MASK;
                dma->destination = destination & DMA_ADDRESS_MASK;
                /* The 12-bit limit of levels 1 and 2 is their count register's; a table entry
                 * carries a 20-bit count on every level (Guardian Heroes moves 0x23000-byte
                 * movie pictures to VDP1 through one level-1 entry). */
                dma->bytes = transfer_bytes(0, bytes);
                dma->descriptor = (dma->descriptor + 12) & DMA_ADDRESS_MASK;
                dma->final_descriptor = (source >> 31) != 0;
            }
        } else if (copy_dma(dma, config[3], copy, user)) {
            ok = true;
        } else {
            ok = transfer_dma(dma, config[3], read, write, user);
        }
        if (!ok || (!dma->bytes && dma->final_descriptor)) {
            dma->active = false;
            active &= ~(1u << level);
            if (ok) {
                if (config[5] & DMA_SOURCE_UPDATE)
                    config[0] = dma->source;
                if (config[5] & DMA_DEST_UPDATE)
                    config[1] = config[5] & DMA_INDIRECT ? dma->descriptor : dma->destination;
                scu->irq_pending |= (unsigned)SCU_IRQ_DMA0 >> level;
            } else {
                scu->irq_pending |= SCU_IRQ_DMA_ILLEGAL;
            }
        }
    }
    if (!active)
        scu->dma_deadline = 0;
}

void saturn_scu_advance_dma(SaturnScu *scu, uint64_t clocks, unsigned triggers,
                            SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user)
{
    run_dma(scu, clocks, triggers, read, write, NULL, user);
}

void saturn_scu_run_dma(SaturnScu *scu, unsigned triggers, SaturnScuDmaRead read,
                        SaturnScuDmaWrite write, SaturnScuDmaCopy copy, void *user)
{
    run_dma(scu, 0, triggers, read, write, copy, user);
}
