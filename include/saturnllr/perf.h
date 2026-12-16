#ifndef SATURNLLR_PERF_H
#define SATURNLLR_PERF_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct SaturnMachine SaturnMachine;

#if SATURNLLR_DEBUG_RINGS
enum { SATURN_PERF_HISTORY = 8192 };
#else
/* Keep the report ABI build-specific; player builds retain no history. */
enum { SATURN_PERF_HISTORY = 1 };
#endif

typedef enum {
    SATURN_PERF_SCHEDULER,
    SATURN_PERF_MASTER,
    SATURN_PERF_SLAVE,
    SATURN_PERF_DISPATCH,
    SATURN_PERF_EXECUTION_MAP,
    SATURN_PERF_BUS_SMPC,
    SATURN_PERF_BUS_CD,
    SATURN_PERF_BUS_SCSP,
    SATURN_PERF_BUS_VDP1,
    SATURN_PERF_BUS_VDP2,
    SATURN_PERF_BUS_SCU,
    SATURN_PERF_BUS_SH2,
    SATURN_PERF_BOARD,
    SATURN_PERF_SMPC,
    SATURN_PERF_CD,
    SATURN_PERF_VDP2_TIMING,
    SATURN_PERF_SCU_TIMERS,
    SATURN_PERF_SCU_DMA,
    SATURN_PERF_SCU_DSP,
    SATURN_PERF_SOUND_CPU,
    SATURN_PERF_VDP1_DRAW,
    SATURN_PERF_SCSP_VOICES,
    SATURN_PERF_SCSP_DSP,
    SATURN_PERF_FILE_READ,
    SATURN_PERF_COMPOSE,
    SATURN_PERF_UPLOAD,
    SATURN_PERF_PRESENT,
    SATURN_PERF_PACING,
    SATURN_PERF_AUDIO_DELIVERY,
    SATURN_PERF_BUCKETS,
} SaturnPerfBucket;

typedef struct {
    uint64_t field, wall_ticks, simulation_ticks;
    uint64_t begin_tick, end_tick;
    uint64_t turns, sampled_turns, board_passes;
    uint64_t sh2_native_instructions[2], sh2_interpreted_instructions[2];
    uint64_t sh2_fallback_episodes[2], sh2_in_fallback[2];
    uint64_t sh2_interrupts[2], sound_instructions;
    uint64_t pad_polls, vdp1_changes, vdp1_commands, vdp1_dots, composed_layer_pixels;
    uint64_t sound_samples, active_slots, sectors;
    uint64_t mmio[SATURN_PERF_BUS_SH2 - SATURN_PERF_BUS_SMPC + 1];
    uint64_t vdp1_framebuffer_reads, vdp2_visible_register_writes;
    uint64_t ticks[SATURN_PERF_BUCKETS];
    uint32_t sampled_boundaries[SATURN_PERF_VDP1_DRAW];
} SaturnPerfFrame;

#ifdef __cplusplus
extern "C" {
#endif

/* Host monotonic tick units. Wall-clock measurements never feed guest time. */
uint64_t saturn_perf_now(void);
uint64_t saturn_perf_frequency(void);
double saturn_machine_perf_boundary_ticks(const SaturnMachine *machine);
const char *saturn_perf_bucket_name(SaturnPerfBucket bucket);
bool saturn_perf_bucket_sampled(SaturnPerfBucket bucket);
bool saturn_machine_perf_read(const SaturnMachine *machine, uint64_t field, SaturnPerfFrame *out);
void saturn_machine_perf_wall(const SaturnMachine *machine, uint64_t begin, uint64_t end);
void saturn_machine_perf_frontend(const SaturnMachine *machine, SaturnPerfBucket bucket, uint64_t ticks);
bool saturn_machine_write_execution_map(const SaturnMachine *machine, FILE *output);

#ifdef __cplusplus
}
#endif

#endif
