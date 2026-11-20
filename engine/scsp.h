#ifndef SATURNLLR_SCSP_H
#define SATURNLLR_SCSP_H

#include "m68k_step.h"

#include <stdbool.h>

enum {
    SATURN_SCSP_RAM_SIZE = 512 * 1024,
    SATURN_SCSP_BASE = 0x05a00000,
    SATURN_SCSP_END = 0x05c00000
};

typedef struct {
    uint16_t value;
    uint8_t prescaler_ticks;
    bool running;
} SaturnScspTimer;

typedef struct {
    uint16_t enabled, pending;
} SaturnScspIrq;

typedef struct {
    uint8_t ram[SATURN_SCSP_RAM_SIZE];
    uint16_t slots[32][12];
    uint16_t fm_stack[64];
    uint16_t dsp_coefficients[64], dsp_addresses[32], dsp_program[512];
    uint16_t dsp_data[368];
    int16_t external_audio[2];
    unsigned dsp_program_words;
    bool dsp_running;
    uint16_t control, dsp_ring, dma[3];
    uint8_t monitor_slot, irq_level_bits[3];
    SaturnScspTimer timers[3];
    SaturnScspIrq sound_irq, main_irq;
    bool running;
    M68kStepResult result;
    M68kStepContext cpu;
    const M68kStepModule *program;
    uint64_t last_clock, target_cycles, clock_fraction, cpu_origin, next_sample;
} SaturnScsp;

void saturn_scsp_power_on(SaturnScsp *sound, const M68kStepModule *program);
void saturn_scsp_run_cpu(SaturnScsp *sound, bool running, uint64_t clocks);
M68kStepResult saturn_scsp_advance(SaturnScsp *sound, uint64_t clocks);
bool saturn_scsp_read(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t *value);
bool saturn_scsp_write(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t value);
bool saturn_scsp_fetch(const SaturnScsp *sound, uint32_t pc, uint16_t *word);
bool saturn_scsp_main_irq(const SaturnScsp *sound);

#endif
