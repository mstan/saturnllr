#ifndef SATURNLLR_SCU_DSP_H
#define SATURNLLR_SCU_DSP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SCU_DSP_LOAD_PC = 1u << 15, SCU_DSP_EXEC = 1u << 16, SCU_DSP_STEP = 1u << 17,
    SCU_DSP_END = 1u << 18, SCU_DSP_OVERFLOW = 1u << 19, SCU_DSP_CARRY = 1u << 20,
    SCU_DSP_ZERO = 1u << 21, SCU_DSP_SIGN = 1u << 22, SCU_DSP_TRANSFER = 1u << 23,
    SCU_DSP_PAUSE = 1u << 25, SCU_DSP_RESUME = 1u << 26
};

typedef struct SaturnScuDsp SaturnScuDsp;
typedef bool (*SaturnScuDspStep)(SaturnScuDsp *);
typedef bool (*SaturnScuDspRun)(SaturnScuDsp *, uint64_t);

typedef struct {
    uint32_t word;
    SaturnScuDspStep execute;
} SaturnScuDspEntry;

typedef struct {
    uint32_t words[256];
    SaturnScuDspRun run;
} SaturnScuDspProgram;

typedef struct SaturnScuDspCatalog {
    const SaturnScuDspEntry *entries;
    size_t count;
    const SaturnScuDspProgram *programs;
    size_t program_count;
} SaturnScuDspCatalog;

struct SaturnScuDsp {
    uint32_t program[256], data[256];
    uint32_t flags, rx, ry, read_address, write_address;
    uint64_t accumulator, product, result, multiply;
    uint16_t loops;
    uint8_t pc, data_port, counters[4], top, delay_pc, executed_pc;
    bool delayed, paused, single_step, end_irq;
    uint64_t deadline, dma_deadline, native_steps, interpreted_steps;
    uint32_t dma_address, dma_count, dma_add;
    unsigned dma_bank, dma_program_index;
    bool dma_write, dma_hold;
    const SaturnScuDspCatalog *catalog;
#ifdef SATURNLLR_FUNCTION_CPU
    const SaturnScuDspProgram *bound;
#endif
};

typedef bool (*SaturnScuDmaRead)(void *, uint32_t, unsigned, uint32_t *);
typedef bool (*SaturnScuDmaWrite)(void *, uint32_t, unsigned, uint32_t);

typedef enum { SATURN_SCU_DSP_OK, SATURN_SCU_DSP_MISS, SATURN_SCU_DSP_UNSUPPORTED } SaturnScuDspResult;

#ifdef SATURNLLR_FUNCTION_CPU
typedef struct {
    SaturnScuDsp next;
    uint64_t publish_at;
} SaturnScuDspEvent;

uint64_t saturn_scu_dsp_next_event(const SaturnScuDsp *, const SaturnScuDspEvent *, uint64_t clocks);
SaturnScuDspResult saturn_scu_dsp_run_events(SaturnScuDsp *, SaturnScuDspEvent *, uint64_t clocks, bool observe,
                                            SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user);
#endif

uint32_t saturn_scu_dsp_read_control(SaturnScuDsp *dsp);
void saturn_scu_dsp_write_control(SaturnScuDsp *dsp, uint32_t value);
bool saturn_scu_dsp_catalog_valid(const SaturnScuDspCatalog *catalog);
SaturnScuDspResult saturn_scu_dsp_advance(SaturnScuDsp *dsp, uint64_t clocks,
                                         SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user);

#endif
