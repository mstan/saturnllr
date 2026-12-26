#ifndef SATURNLLR_SCSP_H
#define SATURNLLR_SCSP_H

#include "m68k_step.h"

#include <stdbool.h>

enum {
    SATURN_SCSP_RAM_SIZE = 512 * 1024,
    SATURN_SCSP_BASE = 0x05a00000,
    SATURN_SCSP_END = 0x05c00000,
    SATURN_DSP_MEMS = 256, SATURN_DSP_MIXS = 320, SATURN_DSP_EFFECT = 352,
    SATURN_SCSP_DSP_STEPS = 128
};

typedef struct {
    uint16_t value;
    uint8_t prescaler_ticks;
    bool running;
} SaturnScspTimer;

typedef struct {
    uint16_t enabled, pending;
} SaturnScspIrq;

typedef enum {
    SATURN_VOICE_OFF, SATURN_VOICE_ATTACK, SATURN_VOICE_DECAY, SATURN_VOICE_SUSTAIN, SATURN_VOICE_RELEASE
} SaturnVoiceEnvelope;

typedef struct {
    uint32_t phase;
    int32_t envelope;
    SaturnVoiceEnvelope stage;
    bool backwards;
} SaturnScspVoice;

typedef struct {
    uint64_t sample;
    uint32_t phase;
} SaturnScspLfo;

typedef struct {
    uint32_t counter, input, accumulator, fraction, previous_input, address_offset;
    uint32_t transfer_address, read_value;
    uint16_t write_value;
    uint8_t read_pending;
    bool write_pending;
} SaturnScspDspState;

typedef struct SaturnScsp SaturnScsp;
typedef void (*SaturnScspDspStep)(SaturnScsp *sound);

typedef struct {
    uint64_t opcode;
    SaturnScspDspStep execute;
} SaturnScspDspEntry;

typedef struct {
    uint64_t opcodes[SATURN_SCSP_DSP_STEPS];
    SaturnScspDspStep execute;
} SaturnScspDspProgram;

typedef struct SaturnScspDspCatalog {
    const SaturnScspDspEntry *entries;
    size_t count;
    const SaturnScspDspProgram *programs;
    size_t program_count;
} SaturnScspDspCatalog;

struct SaturnScsp {
    uint8_t ram[SATURN_SCSP_RAM_SIZE];
    uint16_t slots[32][12];
    SaturnScspVoice voices[32];
#ifdef SATURNLLR_BLOCK_AUDIO
    uint32_t active_voices;
#endif
    SaturnScspLfo lfos[32];
    uint32_t noise;
    int32_t envelope_step[2][64];
    uint16_t envelope_gain[1024], total_gain[256];
    uint16_t lfo_gain[2][8][256];
    unsigned fm_position;
    uint16_t fm_stack[64];
    uint16_t dsp_coefficients[64], dsp_addresses[32], dsp_program[512];
    uint16_t dsp_data[368];
    int16_t external_audio[2];
    SaturnScspDspState dsp;
    const SaturnScspDspCatalog *dsp_catalog;
#ifdef SATURNLLR_BLOCK_AUDIO
    SaturnScspDspStep dsp_block;
#else
    SaturnScspDspStep dsp_steps[SATURN_SCSP_DSP_STEPS];
#endif
    unsigned dsp_miss;
    bool dsp_touched, dsp_program_dirty;
    uint16_t control, dsp_ring, dma[3];
    uint8_t monitor_slot, irq_level_bits[3];
    SaturnScspTimer timers[3];
    SaturnScspIrq sound_irq, main_irq;
    bool running;
    M68kStepResult result;
    M68kStepContext cpu;
    const M68kStepModule *program;
    const M68kStepModule *const *additional_programs;
    size_t additional_program_count;
#ifdef SATURNLLR_BLOCK_AUDIO
    const M68kStepEntry **bound_code;
    size_t bound_words, bound_ram_bytes;
#endif
    uint64_t last_clock, target_cycles, clock_fraction, cpu_origin, next_sample;
    unsigned clock_hz;
    uint64_t samples, audible_samples;
    uint64_t cpu_native_steps, cpu_interpreted_steps;
    uint64_t dsp_retired_steps, dsp_native_steps, dsp_interpreted_steps;
    struct SaturnProfiler *profile;
    void (*external_source)(void *, int16_t[2]);
    void *external_user;
    void (*audio_sink)(void *, int16_t, int16_t);
    void *audio_user;
};

void saturn_scsp_power_on(SaturnScsp *sound, const M68kStepModule *program);
M68kStepResult saturn_m68k_interpret(M68kStepContext *context);
unsigned saturn_scsp_ram_capacity(const SaturnScsp *sound);
#ifdef SATURNLLR_BLOCK_AUDIO
bool saturn_scsp_bind_code(SaturnScsp *sound);
void saturn_scsp_release_code(SaturnScsp *sound);
void saturn_scsp_store_ram(SaturnScsp *sound, unsigned offset, unsigned bytes, uint32_t value);
M68kStepResult saturn_scsp_run_bound_code(SaturnScsp *sound, uint64_t until_cycle);
#endif
void saturn_scsp_clock_reset(SaturnScsp *sound, unsigned clock_hz);
void saturn_scsp_run_cpu(SaturnScsp *sound, bool running, uint64_t clocks);
M68kStepResult saturn_scsp_advance(SaturnScsp *sound, uint64_t clocks);
uint64_t saturn_scsp_deadline(const SaturnScsp *sound);
uint64_t saturn_scsp_sample_deadline(const SaturnScsp *sound);
bool saturn_scsp_read(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t *value);
bool saturn_scsp_write(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t value);
bool saturn_scsp_fetch(const SaturnScsp *sound, uint32_t pc, uint16_t *word);
bool saturn_scsp_main_irq(const SaturnScsp *sound);
void saturn_scsp_init_voices(SaturnScsp *sound);
bool saturn_scsp_execute_keys(SaturnScsp *sound, unsigned slot, uint16_t control);
void saturn_scsp_set_lfo(SaturnScsp *sound, unsigned slot, uint16_t control);
bool saturn_scsp_mix_voices(SaturnScsp *sound);
/* The first voice, playing or keyed on, with settings this sound chip does not play. */
bool saturn_scsp_voice_miss(const SaturnScsp *sound, unsigned *slot);
uint64_t saturn_scsp_dsp_opcode(const SaturnScsp *sound, unsigned step);
bool saturn_scsp_dsp_catalog_valid(const SaturnScspDspCatalog *catalog);
bool saturn_scsp_run_dsp(SaturnScsp *sound);
void saturn_scsp_dsp_input(SaturnScsp *sound, unsigned input, int32_t value);

#endif
