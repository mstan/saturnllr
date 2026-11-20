#ifndef SATURNLLR_SCU_H
#define SATURNLLR_SCU_H

#include <stdbool.h>
#include <stdint.h>

enum {
    SCU_IRQ_VBLANK_IN = 1 << 0, SCU_IRQ_VBLANK_OUT = 1 << 1, SCU_IRQ_HBLANK_IN = 1 << 2,
    SCU_IRQ_SOUND = 1 << 6, SCU_IRQ_SMPC = 1 << 7, SCU_IRQ_DRAW_END = 1 << 13
};

typedef struct {
    uint32_t dma_config[3][6];
    uint32_t irq_mask, irq_pending;
    uint32_t abus_setup[2];
    uint16_t timer_compare, timer_reload, timer_mode;
    uint8_t refresh, sdram_select;
} SaturnScu;

void saturn_scu_power_on(SaturnScu *scu);
unsigned saturn_scu_interrupt(const SaturnScu *scu, uint8_t *vector);
void saturn_scu_ack_interrupt(SaturnScu *scu, uint8_t vector);
bool saturn_scu_read(const SaturnScu *scu, uint32_t address, unsigned size, uint32_t *value);
bool saturn_scu_write(SaturnScu *scu, uint32_t address, unsigned size, uint32_t value);

#endif
