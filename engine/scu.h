#ifndef SATURNLLR_SCU_H
#define SATURNLLR_SCU_H

#include "scu_dsp.h"

#include <stdbool.h>
#include <stdint.h>

enum {
    SCU_IRQ_VBLANK_IN = 1 << 0, SCU_IRQ_VBLANK_OUT = 1 << 1, SCU_IRQ_HBLANK_IN = 1 << 2,
    SCU_IRQ_TIMER0 = 1 << 3, SCU_IRQ_TIMER1 = 1 << 4,
    SCU_IRQ_DSP_END = 1 << 5, SCU_IRQ_SOUND = 1 << 6, SCU_IRQ_SMPC = 1 << 7,
    SCU_IRQ_DMA0 = 1 << 11, SCU_IRQ_DMA_ILLEGAL = 1 << 12, SCU_IRQ_DRAW_END = 1 << 13
};

typedef struct {
    uint32_t source, destination, bytes, descriptor;
    bool active, final_descriptor;
} SaturnScuDma;

typedef struct {
    uint32_t dma_config[3][6];
    SaturnScuDma dma[3];
    uint64_t dma_deadline, timer_deadline;
    uint32_t irq_mask, irq_pending;
    uint32_t abus_setup[2];
    uint16_t timer_compare, timer_reload, timer_mode;
    uint8_t refresh, sdram_select, dma_start_factors;
    SaturnScuDsp dsp;
#ifdef SATURNLLR_FUNCTION_CPU
    SaturnScuDspEvent dsp_event;
#endif
} SaturnScu;

void saturn_scu_power_on(SaturnScu *scu);
unsigned saturn_scu_interrupt(const SaturnScu *scu, uint8_t *vector);
void saturn_scu_ack_interrupt(SaturnScu *scu, uint8_t vector);
bool saturn_scu_read(SaturnScu *scu, uint32_t address, unsigned size, uint32_t *value);
bool saturn_scu_write(SaturnScu *scu, uint32_t address, unsigned size, uint32_t value);
unsigned saturn_scu_advance_timers(SaturnScu *scu, uint64_t clocks, unsigned edges,
                                   unsigned line, uint64_t hblank_clock);
void saturn_scu_advance_dma(SaturnScu *scu, uint64_t clocks, unsigned triggers,
                            SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user);
typedef bool (*SaturnScuDmaCopy)(void *user, uint32_t source, uint32_t destination, uint32_t bytes);
void saturn_scu_run_dma(SaturnScu *scu, unsigned triggers, SaturnScuDmaRead read,
                        SaturnScuDmaWrite write, SaturnScuDmaCopy copy, void *user);

#endif
