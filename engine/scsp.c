#include "scsp.h"
#include "perf.h"
#include "clock.h"
#include "memory.h"

#include <string.h>

#ifdef SATURNLLR_M68K_FALLBACK
M68kStepResult saturn_m68k_interpret(M68kStepContext *context);
#endif

enum {
    SCSP_RAM_WINDOW = 0x100000,
    SCSP_CONTROL = 0x100400,
    SCSP_DSP_RING = 0x100402,
    SCSP_MIDI_INPUT = 0x100404,
    SCSP_MIDI_OUTPUT = 0x100406,
    SCSP_SLOT_MONITOR = 0x100408,
    SCSP_DMA_START_ADDRESS = 0x100412,
    SCSP_DMA_REG_ADDRESS = 0x100414,
    SCSP_DMA_CONTROL = 0x100416,
    SCSP_TIMER_A = 0x100418,
    SCSP_TIMER_B = 0x10041a,
    SCSP_TIMER_C = 0x10041c,
    SCSP_SCIEB = 0x10041e,
    SCSP_SCIPD = 0x100420,
    SCSP_SCIRE = 0x100422,
    SCSP_SCILV0 = 0x100424,
    SCSP_SCILV1 = 0x100426,
    SCSP_SCILV2 = 0x100428,
    SCSP_MCIEB = 0x10042a,
    SCSP_MCIPD = 0x10042c,
    SCSP_MCIRE = 0x10042e,
    SCSP_FM_STACK = 0x100600,
    SCSP_FM_STACK_END = 0x100680,
    SCSP_DSP_COEF = 0x100700,
    SCSP_DSP_ADDRESS = 0x100780,
    SCSP_DSP_ADDRESS_READ_MIRROR = 0x1007c0,
    SCSP_DSP_PROGRAM = 0x100800,
    SCSP_DSP_TEMP = 0x100c00,
    SCSP_DSP_MIX = 0x100e80,
    SCSP_DSP_EFFECT = 0x100ec0,
    SCSP_DSP_EXTERNAL_LEFT = 0x100ee0,
    SCSP_DSP_EXTERNAL_RIGHT = 0x100ee2,
    CONTROL_MEM4MB = 0x0200,
    CONTROL_WRITABLE = 0x030f,
    SLOT_KEY_EXECUTE = 1 << 12,
    IRQ_REQUEST = 1 << 5,
    IRQ_TIMER_A = 1 << 6,
    IRQ_SAMPLE = 1 << 10,
    IRQ_WRITABLE = 0x07ff,
    SOUND_CYCLES_PER_SAMPLE = 256,
    SOUND_CPU_HZ = 11289600
};

#ifdef SATURNLLR_BLOCK_AUDIO
static bool render_before_access(SaturnScsp *sound, uint32_t address, bool write);
#endif

unsigned saturn_scsp_ram_capacity(const SaturnScsp *sound)
{
    return (sound->control & CONTROL_MEM4MB) ? SATURN_SCSP_RAM_SIZE : SATURN_SCSP_RAM_SIZE / 2;
}

static uint32_t ram_offset(const SaturnScsp *sound, uint32_t address)
{
    return address & (saturn_scsp_ram_capacity(sound) - 1);
}

static uint16_t merge_word(uint16_t previous, uint16_t mask, uint16_t value)
{
    return (uint16_t)((previous & ~mask) | (value & mask));
}

static bool read_control(const SaturnScsp *sound, uint32_t address, uint16_t *value)
{
    switch (address) {
    case SCSP_CONTROL: *value = sound->control; return true;
    case SCSP_DSP_RING: *value = sound->dsp_ring; return true;
    case SCSP_MIDI_INPUT: *value = 0x0900; return true; /* Both MIDI FIFOs are empty. */
    case SCSP_SLOT_MONITOR:
        *value = (uint16_t)((sound->voices[sound->monitor_slot].phase >> 17) & 0x0780);
        return true;
    case SCSP_MIDI_OUTPUT:
    case SCSP_SCIRE:
    case SCSP_MCIRE: *value = 0; return true;
    case SCSP_DMA_START_ADDRESS:
    case SCSP_DMA_REG_ADDRESS:
    case SCSP_DMA_CONTROL: *value = sound->dma[(address - SCSP_DMA_START_ADDRESS) / 2]; return true;
    case SCSP_TIMER_A:
    case SCSP_TIMER_B:
    case SCSP_TIMER_C: *value = sound->timers[(address - SCSP_TIMER_A) / 2].value; return true;
    case SCSP_SCIEB: *value = sound->sound_irq.enabled; return true;
    case SCSP_SCIPD: *value = sound->sound_irq.pending; return true;
    case SCSP_SCILV0:
    case SCSP_SCILV1:
    case SCSP_SCILV2: *value = sound->irq_level_bits[(address - SCSP_SCILV0) / 2]; return true;
    case SCSP_MCIEB: *value = sound->main_irq.enabled; return true;
    case SCSP_MCIPD: *value = sound->main_irq.pending; return true;
    default: return false;
    }
}

static bool write_control(SaturnScsp *sound, uint32_t address, uint16_t mask, uint16_t value)
{
    switch (address) {
    case SCSP_CONTROL:
        sound->control = merge_word(sound->control, mask & CONTROL_WRITABLE, value);
        return true;
    case SCSP_DSP_RING:
        sound->dsp_ring = merge_word(sound->dsp_ring, mask & 0x03ff, value);
        return true;
    case SCSP_MIDI_INPUT:
        return true;
    case SCSP_SLOT_MONITOR:
        sound->monitor_slot = (uint8_t)(merge_word((uint16_t)(sound->monitor_slot << 11),
                                                   mask & 0xf800, value) >> 11);
        return true;
    case SCSP_DMA_START_ADDRESS:
    case SCSP_DMA_REG_ADDRESS:
    case SCSP_DMA_CONTROL: {
        if (address == SCSP_DMA_CONTROL && (value & mask & 0x1000))
            return false;
        uint16_t *reg = &sound->dma[(address - SCSP_DMA_START_ADDRESS) / 2];
        *reg = merge_word(*reg, mask & (address == SCSP_DMA_CONTROL ? 0x6ffe : 0xfffe), value);
        return true;
    }
    case SCSP_TIMER_A:
    case SCSP_TIMER_B:
    case SCSP_TIMER_C: {
        SaturnScspTimer *timer = &sound->timers[(address - SCSP_TIMER_A) / 2];
        timer->value = merge_word(timer->value, mask & 0x07ff, value);
        timer->prescaler_ticks = 0;
        timer->running = (timer->value & 0xff) != 0xff;
        return true;
    }
    case SCSP_SCIEB:
        sound->sound_irq.enabled = merge_word(sound->sound_irq.enabled, mask & IRQ_WRITABLE, value);
        return true;
    case SCSP_SCIPD: sound->sound_irq.pending |= value & mask & IRQ_REQUEST; return true;
    case SCSP_SCIRE: sound->sound_irq.pending &= (uint16_t)~(value & mask); return true;
    case SCSP_SCILV0:
    case SCSP_SCILV1:
    case SCSP_SCILV2: {
        uint8_t *bits = &sound->irq_level_bits[(address - SCSP_SCILV0) / 2];
        *bits = (uint8_t)merge_word(*bits, mask, value);
        return true;
    }
    case SCSP_MCIEB:
        sound->main_irq.enabled = merge_word(sound->main_irq.enabled, mask & IRQ_WRITABLE, value);
        return true;
    case SCSP_MCIPD: sound->main_irq.pending |= value & mask & IRQ_REQUEST; return true;
    case SCSP_MCIRE: sound->main_irq.pending &= (uint16_t)~(value & mask); return true;
    default: return false;
    }
}

static bool write_slot(SaturnScsp *sound, uint32_t address, uint16_t mask, uint16_t value)
{
    const unsigned slot = (address - SCSP_RAM_WINDOW) / 32;
    const unsigned word = (address & 0x1f) / 2;
    if (word >= 12)
        return true;
    uint16_t *reg = &sound->slots[slot][word];
    const uint16_t next = merge_word(*reg, mask, value);
    if (word == 0 && (next & SLOT_KEY_EXECUTE))
        return saturn_scsp_execute_keys(sound, slot, next);
    if (word == 9)
        saturn_scsp_set_lfo(sound, slot, next);
    *reg = next;
    return true;
}

static bool read_register(const SaturnScsp *sound, uint32_t address, uint16_t *value)
{
    if (address < SCSP_CONTROL) {
        const unsigned word = (address & 0x1f) / 2;
        *value = word < 12 ? sound->slots[(address - SCSP_RAM_WINDOW) / 32][word] : 0;
    } else if (address < SCSP_FM_STACK) {
        return read_control(sound, address, value);
    } else if (address < SCSP_FM_STACK_END) {
        *value = sound->fm_stack[(address - SCSP_FM_STACK) / 2];
    } else if (address >= SCSP_DSP_COEF && address < SCSP_DSP_ADDRESS) {
        *value = sound->dsp_coefficients[(address - SCSP_DSP_COEF) / 2];
    } else if (address >= SCSP_DSP_ADDRESS && address < SCSP_DSP_PROGRAM) {
        *value = sound->dsp_addresses[((address - SCSP_DSP_ADDRESS) & 0x3f) / 2];
    } else if (address >= SCSP_DSP_PROGRAM && address < SCSP_DSP_TEMP) {
        *value = sound->dsp_program[(address - SCSP_DSP_PROGRAM) / 2];
    } else if (address >= SCSP_DSP_TEMP && address < SCSP_DSP_EXTERNAL_LEFT) {
        *value = sound->dsp_data[(address - SCSP_DSP_TEMP) / 2];
    } else if (address == SCSP_DSP_EXTERNAL_LEFT || address == SCSP_DSP_EXTERNAL_RIGHT) {
        *value = (uint16_t)sound->external_audio[(address - SCSP_DSP_EXTERNAL_LEFT) / 2];
    } else {
        return false;
    }
    return true;
}

static bool write_register(SaturnScsp *sound, uint32_t address, uint16_t mask, uint16_t value)
{
    uint16_t *reg;
    if (address < SCSP_CONTROL) {
        return write_slot(sound, address, mask, value);
    } else if (address < SCSP_FM_STACK) {
        return write_control(sound, address, mask, value);
    } else if (address < SCSP_FM_STACK_END) {
        reg = &sound->fm_stack[(address - SCSP_FM_STACK) / 2];
    } else if (address >= SCSP_DSP_COEF && address < SCSP_DSP_ADDRESS) {
        reg = &sound->dsp_coefficients[(address - SCSP_DSP_COEF) / 2];
        mask &= 0xfff8;
    } else if (address >= SCSP_DSP_ADDRESS && address < SCSP_DSP_ADDRESS_READ_MIRROR) {
        reg = &sound->dsp_addresses[(address - SCSP_DSP_ADDRESS) / 2];
    } else if (address >= SCSP_DSP_ADDRESS_READ_MIRROR && address < SCSP_DSP_PROGRAM) {
        return true; /* This alias is readable, but does not take writes. */
    } else if (address >= SCSP_DSP_PROGRAM && address < SCSP_DSP_TEMP) {
        reg = &sound->dsp_program[(address - SCSP_DSP_PROGRAM) / 2];
        const uint16_t next = merge_word(*reg, mask, value);
        sound->dsp_touched |= next != 0;
        sound->dsp_program_dirty |= next != *reg;
    } else if (address >= SCSP_DSP_TEMP && address < SCSP_DSP_EXTERNAL_LEFT) {
        reg = &sound->dsp_data[(address - SCSP_DSP_TEMP) / 2];
        if (!(address & 2) && address < SCSP_DSP_EFFECT)
            mask &= address < SCSP_DSP_MIX ? 0x00ff : 0x000f;
        if (address < SCSP_DSP_MIX)
            sound->dsp_touched |= (value & mask) != 0;
    } else if (address == SCSP_DSP_EXTERNAL_LEFT || address == SCSP_DSP_EXTERNAL_RIGHT) {
        return true; /* Digital input samples are read-only. */
    } else {
        return false;
    }
    *reg = merge_word(*reg, mask, value);
    return true;
}

static bool read_sound(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t *value)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    if (!render_before_access(sound, address, false))
        return false;
#endif
    if (address < SCSP_RAM_WINDOW) {
        *value = saturn_read_be(sound->ram + ram_offset(sound, address), size);
        return true;
    }
    uint16_t first;
    if (!read_register(sound, address & ~1u, &first))
        return false;
    if (size == 4) {
        uint16_t second;
        if (!read_register(sound, address + 2, &second))
            return false;
        *value = ((uint32_t)first << 16) | second;
    } else {
        *value = size == 2 ? first : (first >> ((address & 1) ? 0 : 8)) & 0xff;
    }
    return true;
}

static bool write_sound(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t value)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    if (!render_before_access(sound, address, true))
        return false;
#endif
    if (address < SCSP_RAM_WINDOW) {
#ifdef SATURNLLR_BLOCK_AUDIO
        saturn_scsp_store_ram(sound, ram_offset(sound, address), size, value);
#else
        saturn_write_be(sound->ram + ram_offset(sound, address), size, value);
#endif
        return true;
    }
#ifdef SATURNLLR_BLOCK_AUDIO
    sound->cpu.block_stop = 1;
#endif
    if (size == 4)
        return write_register(sound, address, 0xffff, (uint16_t)(value >> 16)) &&
               write_register(sound, address + 2, 0xffff, (uint16_t)value);
    if (size == 1) {
        const unsigned shift = (address & 1) ? 0 : 8;
        return write_register(sound, address & ~1u, (uint16_t)(0xffu << shift),
                              (uint16_t)(value << shift));
    }
    return write_register(sound, address, 0xffff, (uint16_t)value);
}

static bool valid_main_access(uint32_t address, unsigned size)
{
    return address >= SATURN_SCSP_BASE && address < SATURN_SCSP_END &&
           (size == 1 || size == 2 || size == 4) && !(address & (size - 1));
}

bool saturn_scsp_read(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t *value)
{
    return valid_main_access(address, size) &&
           read_sound(sound, address - SATURN_SCSP_BASE, size, value);
}

bool saturn_scsp_write(SaturnScsp *sound, uint32_t address, unsigned size, uint32_t value)
{
    return valid_main_access(address, size) &&
           write_sound(sound, address - SATURN_SCSP_BASE, size, value);
}

bool saturn_scsp_fetch(const SaturnScsp *sound, uint32_t pc, uint16_t *word)
{
    if (pc >= SCSP_RAM_WINDOW || (pc & 1))
        return false;
    *word = (uint16_t)saturn_read_be(sound->ram + ram_offset(sound, pc), 2);
    return true;
}

static M68kStepBusResult sound_read8(void *user, uint32_t address, uint8_t *value)
{
    uint32_t word;
    if (!read_sound(user, address, 1, &word))
        return M68K_BUS_FAULT;
    *value = (uint8_t)word;
    return M68K_BUS_OK;
}

static M68kStepBusResult sound_read16(void *user, uint32_t address, uint16_t *value)
{
    uint32_t word;
    if (!read_sound(user, address, 2, &word))
        return M68K_BUS_FAULT;
    *value = (uint16_t)word;
    return M68K_BUS_OK;
}

static M68kStepBusResult sound_write8(void *user, uint32_t address, uint8_t value)
{
    return write_sound(user, address, 1, value) ? M68K_BUS_OK : M68K_BUS_FAULT;
}

static M68kStepBusResult sound_write16(void *user, uint32_t address, uint16_t value)
{
    return write_sound(user, address, 2, value) ? M68K_BUS_OK : M68K_BUS_FAULT;
}

static M68kStepBusResult sound_fetch16(void *user, uint32_t address, uint16_t *word)
{
    return saturn_scsp_fetch(user, address, word) ? M68K_BUS_OK : M68K_BUS_FAULT;
}

static void reset_sound_cpu(SaturnScsp *sound)
{
    static const M68kStepBus bus = {
        .read8 = sound_read8, .read16 = sound_read16,
        .write8 = sound_write8, .write16 = sound_write16, .fetch16 = sound_fetch16
    };
    m68k_step_init(&sound->cpu, &bus, sound);
}

void saturn_scsp_power_on(SaturnScsp *sound, const M68kStepModule *program)
{
    memset(sound, 0, sizeof(*sound));
    saturn_scsp_init_voices(sound);
    sound->program = program;
    sound->next_sample = SOUND_CYCLES_PER_SAMPLE;
    sound->clock_hz = SATURN_NTSC_320_HZ;
    reset_sound_cpu(sound);
}

void saturn_scsp_clock_reset(SaturnScsp *sound, unsigned clock_hz)
{
    const uint64_t fraction = sound->clock_fraction * clock_hz / sound->clock_hz;
    /* Reset the chip register files and running processors. Sound RAM and the
       host audio clock continue across an SMPC frequency change. */
    uint8_t *state = (uint8_t *)sound;
    memset(state + offsetof(SaturnScsp, slots), 0, offsetof(SaturnScsp, dsp_catalog) - offsetof(SaturnScsp, slots));
#ifdef SATURNLLR_BLOCK_AUDIO
    const size_t dsp_runtime = offsetof(SaturnScsp, dsp_block);
#else
    const size_t dsp_runtime = offsetof(SaturnScsp, dsp_steps);
#endif
    memset(state + dsp_runtime, 0, offsetof(SaturnScsp, cpu) - dsp_runtime);
    saturn_scsp_init_voices(sound);
    reset_sound_cpu(sound);
    sound->clock_hz = clock_hz;
    sound->clock_fraction = fraction;
}

static void advance_clock(SaturnScsp *sound, uint64_t clocks)
{
    /* A function-native sound access can run ahead of the other SH-2's board event. */
    if (clocks <= sound->last_clock)
        return;
    const uint64_t scaled = sound->clock_fraction + (clocks - sound->last_clock) * SOUND_CPU_HZ;
    sound->target_cycles += scaled / sound->clock_hz;
    sound->clock_fraction = scaled % sound->clock_hz;
    sound->last_clock = clocks;
}

void saturn_scsp_run_cpu(SaturnScsp *sound, bool running, uint64_t clocks)
{
    if (sound->running == running)
        return;
#ifdef SATURNLLR_BLOCK_AUDIO
    if (!running)
        saturn_scsp_advance(sound, clocks);
#endif
    sound->running = running;
    if (running) {
        advance_clock(sound, clocks);
        sound->cpu_origin = sound->target_cycles;
        sound->result = m68k_step_reset(&sound->cpu);
#ifdef SATURNLLR_BLOCK_AUDIO
        if (sound->result == M68K_STEP_OK && !saturn_scsp_bind_code(sound))
            sound->result = M68K_STEP_UNSUPPORTED;
#endif
    }
}

bool saturn_scsp_main_irq(const SaturnScsp *sound)
{
    return (sound->main_irq.enabled & sound->main_irq.pending) != 0;
}

static unsigned sound_irq_level(const SaturnScsp *sound)
{
    const uint16_t pending = sound->sound_irq.enabled & sound->sound_irq.pending;
    if (!pending)
        return 0;
    unsigned level = 0;
    for (unsigned source = 0; source < 8; ++source) {
        const uint16_t group = source == 7 ? 0x780 : (uint16_t)(1u << source);
        if (pending & group) {
            const unsigned configured = ((sound->irq_level_bits[0] >> source) & 1) |
                                        (((sound->irq_level_bits[1] >> source) & 1) << 1) |
                                        (((sound->irq_level_bits[2] >> source) & 1) << 2);
            if (configured > level)
                level = configured;
        }
    }
    return level;
}

static void tick_sample(SaturnScsp *sound)
{
    uint16_t events = IRQ_SAMPLE;
    for (unsigned i = 0; i < 3; ++i) {
        SaturnScspTimer *timer = &sound->timers[i];
        if (timer->running && ++timer->prescaler_ticks == (1u << (timer->value >> 8))) {
            timer->prescaler_ticks = 0;
            if ((++timer->value & 0xff) == 0xff) {
                timer->running = false;
                events |= (uint16_t)(IRQ_TIMER_A << i);
            }
        }
    }
    sound->sound_irq.pending |= events;
    sound->main_irq.pending |= events;
    sound->next_sample += SOUND_CYCLES_PER_SAMPLE;
    if (sound->external_source)
        sound->external_source(sound->external_user, sound->external_audio);
    SaturnProfiler *profile = sound->profile;
    uint64_t start = saturn_profile_exact_begin(profile);
    const bool dsp_ok = saturn_scsp_run_dsp(sound);
    saturn_profile_exact_end(profile, SATURN_PERF_SCSP_DSP, start);
    if (!dsp_ok) {
        sound->result = M68K_STEP_UNSUPPORTED;
        return;
    }
    start = saturn_profile_exact_begin(profile);
    const bool voices_ok = saturn_scsp_mix_voices(sound);
    saturn_profile_exact_end(profile, SATURN_PERF_SCSP_VOICES, start);
    if (!voices_ok)
        sound->result = M68K_STEP_UNSUPPORTED;
}

#ifdef SATURNLLR_BLOCK_AUDIO
static void render_samples(SaturnScsp *sound, uint64_t until_cycle)
{
    while (sound->next_sample <= until_cycle && sound->result == M68K_STEP_OK)
        tick_sample(sound);
}

static bool render_before_access(SaturnScsp *sound, uint32_t address, bool write)
{
    if (sound->cpu.fault_escape &&
        (address >= SCSP_RAM_WINDOW || sound->dsp_touched || (write && sound->active_voices)))
        render_samples(sound, sound->cpu_origin + sound->cpu.state.cycles);
    return sound->result == M68K_STEP_OK;
}

static uint64_t sample_event(const SaturnScsp *sound)
{
    const unsigned irq = (sound->sound_irq.enabled & ~sound->sound_irq.pending) |
                         (sound->main_irq.enabled & ~sound->main_irq.pending);
    if (irq & IRQ_SAMPLE)
        return sound->next_sample;
    unsigned samples = 32;
    for (unsigned i = 0; i < 3; ++i) {
        const SaturnScspTimer *timer = &sound->timers[i];
        if (timer->running && (irq & (IRQ_TIMER_A << i))) {
            const unsigned prescale = 1u << (timer->value >> 8);
            const unsigned left = (255 - (timer->value & 255)) * prescale - timer->prescaler_ticks;
            if (left < samples)
                samples = left;
        }
    }
    return sound->next_sample + (samples - 1) * SOUND_CYCLES_PER_SAMPLE;
}
#endif

#ifndef SATURNLLR_BLOCK_AUDIO
static M68kStepResult sound_step(SaturnScsp *sound)
{
    const uint64_t before = sound->cpu.state.instructions;
    M68kStepResult result = m68k_step_module_execute(&sound->cpu, sound->program);
    for (size_t i = 0; result == M68K_STEP_MISS && i < sound->additional_program_count; ++i)
        result = m68k_step_module_execute(&sound->cpu, sound->additional_programs[i]);
    if (result == M68K_STEP_OK) {
        sound->cpu_native_steps += sound->cpu.state.instructions - before;
        return result;
    }
#ifdef SATURNLLR_M68K_FALLBACK
    if (result == M68K_STEP_MISS) {
#ifdef SATURNLLR_STOP_ON_MISS
        return result;
#endif
        result = saturn_m68k_interpret(&sound->cpu);
        sound->cpu_interpreted_steps += sound->cpu.state.instructions - before;
    }
#endif
    return result;
}
#endif

static uint64_t clock_for_sound_cycle(const SaturnScsp *sound, uint64_t next)
{
    if (next <= sound->target_cycles)
        return sound->last_clock;
    const uint64_t remaining = (next - sound->target_cycles) * sound->clock_hz - sound->clock_fraction;
    return sound->last_clock + (remaining + SOUND_CPU_HZ - 1) / SOUND_CPU_HZ;
}

uint64_t saturn_scsp_sample_deadline(const SaturnScsp *sound)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    return clock_for_sound_cycle(sound, sample_event(sound));
#else
    return clock_for_sound_cycle(sound, sound->next_sample);
#endif
}

uint64_t saturn_scsp_deadline(const SaturnScsp *sound)
{
#ifndef SATURNLLR_BLOCK_AUDIO
    uint64_t next = sound->next_sample;
    if (sound->running) {
        const uint64_t cpu_time = sound->cpu_origin + sound->cpu.state.cycles;
        if (cpu_time < next)
            next = cpu_time + 1;
    }
    return clock_for_sound_cycle(sound, next);
#else
    return saturn_scsp_sample_deadline(sound);
#endif
}

M68kStepResult saturn_scsp_advance(SaturnScsp *sound, uint64_t clocks)
{
    advance_clock(sound, clocks);
    while (sound->result == M68K_STEP_OK) {
        const uint64_t cpu_time = sound->cpu_origin + sound->cpu.state.cycles;
#ifdef SATURNLLR_BLOCK_AUDIO
        const uint64_t event = sample_event(sound);
        const uint64_t next = event < sound->target_cycles ? event : sound->target_cycles;
        if (!sound->running || cpu_time >= next) {
            render_samples(sound, next);
            if (next == sound->target_cycles)
                break;
            continue;
        }
#else
        if (sound->next_sample <= sound->target_cycles &&
            (!sound->running || sound->next_sample <= cpu_time)) {
            tick_sample(sound);
            continue;
        }
        if (!sound->running || cpu_time >= sound->target_cycles)
            break;
        const uint64_t next = sound->next_sample < sound->target_cycles ?
                              sound->next_sample : sound->target_cycles;
#endif

        const bool interrupted = m68k_step_interrupt(&sound->cpu, sound_irq_level(sound)) != 0;
        if (sound->cpu.state.fault) {
            sound->result = (M68kStepResult)sound->cpu.state.fault;
        } else if (!interrupted) {
            if (sound->cpu.state.stopped) {
                sound->cpu.state.cycles = next - sound->cpu_origin;
            } else {
#ifdef SATURNLLR_BLOCK_AUDIO
                sound->result = saturn_scsp_run_bound_code(sound, next - sound->cpu_origin);
#else
                sound->result = sound_step(sound);
#endif
            }
        }
    }
    return sound->result;
}
