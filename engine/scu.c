#include "scu.h"

enum { SCU_BASE = 0x05fe0000, SCU_DMA_STATUS = 0x7c, SCU_VECTOR_BASE = 0x40 };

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

bool saturn_scu_read(const SaturnScu *scu, uint32_t address, unsigned size, uint32_t *value)
{
    if (size != 4)
        return false;
    switch (address - SCU_BASE) {
    case SCU_DMA_STATUS: *value = 0; return true; // All three levels idle.
    case 0x80: *value = 0; return true; // DSP halted.
    case 0xa0: *value = scu->irq_mask; return true;
    case 0xa4: *value = scu->irq_pending; return true;
    case 0xb8: *value = scu->refresh; return true;
    case 0xc4: *value = scu->sdram_select; return true;
    case 0xc8: *value = 4; return true;
    default: return false;
    }
}

bool saturn_scu_write(SaturnScu *scu, uint32_t address, unsigned size, uint32_t value)
{
    const uint32_t offset = address - SCU_BASE;
    if (size != 4 || (offset & 3))
        return false;
    if (offset < 0x60) {
        const unsigned level = offset >> 5;
        const unsigned reg = (offset & 0x1f) >> 2;
        const uint32_t masks[] = {0x07ffffff, 0x07ffffff,
                                  level == 0 ? 0xfffff : 0xfff,
                                  0x107, 0x101, 0x01010107};
        // Configuration is visible before scheduling is wired. Reject arming or starting DMA.
        if (reg >= 6 || (reg == 4 && (value & masks[reg])))
            return false;
        scu->dma_config[level][reg] = value & masks[reg];
        return true;
    }
    switch (offset) {
    case 0x60: return true; // Force-stop with every level idle.
    case 0x80: return value == 0; // Halted DSP with zero PC.
    case 0x90: scu->timer_compare = (uint16_t)(value & 0x3ff); return true;
    case 0x94: scu->timer_reload = (uint16_t)(value & 0x1ff); return true;
    case 0x98:
        if (value & 1)
            return false;
        scu->timer_mode = (uint16_t)(value & 0x100);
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
