#ifndef SATURNLLR_SCU_H
#define SATURNLLR_SCU_H

#include <stdbool.h>
#include <stdint.h>

enum { SCU_IRQ_SMPC = 1 << 7, SCU_SMPC_LEVEL = 8, SCU_SMPC_VECTOR = 0x47 };

typedef struct {
    uint32_t dma_config[3][6];
    uint32_t irq_mask, irq_pending;
    uint32_t abus_setup[2];
    uint16_t timer_compare, timer_reload, timer_mode;
    uint8_t refresh, sdram_select;
} SaturnScu;

void saturn_scu_power_on(SaturnScu *scu);
bool saturn_scu_read(const SaturnScu *scu, uint32_t address, unsigned size, uint32_t *value);
bool saturn_scu_write(SaturnScu *scu, uint32_t address, unsigned size, uint32_t value);

#endif
