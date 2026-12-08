#include "saturnllr/machine.h"
#include "saturnllr/mods.h"
#ifdef SATURNLLR_DIRECT_BOOT
#include "boot_direct.h"
#endif
#include "clock.h"
#include "cd_block.h"
#include "execution_map.h"
#include "memory.h"
#include "perf.h"
#include "scsp.h"
#include "scu.h"
#include "smpc.h"
#include "vdp1.h"
#include "vdp2.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "video_gpu.h"
#endif
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
#include "native_dispatch.h"
#endif
#ifdef SATURNLLR_FUNCTION_CPU
#include "function_fiber.h"
#include "function_images.h"
#include "sh2_recomp/operations.h"
#endif

#include "sh2_recomp/sh7604_bsc.h"
#include "sh2_recomp/sh7604_cache.h"
#include "sh2_recomp/sh7604_divu.h"
#include "sh2_recomp/sh7604_dmac.h"
#include "sh2_recomp/sh7604_frt.h"
#if defined(SATURNLLR_SH2_INTERPRETER) || defined(SATURNLLR_SH2_DIAGNOSTIC_FALLBACK)
#include "sh2_recomp/interpreter.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WORK_RAM_SIZE = 1024 * 1024 };

typedef struct {
    SaturnMachine *machine;
    Sh2Context context;
    Sh7604Bsc bsc;
    Sh7604System system;
    Sh7604Cache cache;
    Sh7604Divu divu;
    Sh7604Dmac dmac;
    Sh7604Frt frt;
    SaturnCpuStats stats;
#ifdef SATURNLLR_FUNCTION_CPU
    Sh2FunctionContext function;
    SaturnFunctionFiber *fiber;
    Sh2StepResult result;
    bool dispatch_resume, interpreter_fallback;
    uint32_t miss_pc;
    SaturnNativeMissReason miss_reason;
#endif
#ifdef SATURNLLR_SH2_INTERPRETER
    uint32_t fetched_pc;
    uint16_t fetched_word;
#endif
} SaturnCpu;

struct SaturnMachine {
    bool mod_transaction;
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    SaturnSh2MissSink miss_sink;
    void *miss_user;
#endif
    const uint8_t *bios;
    const Sh2Catalog *firmware;
    const SaturnFirmwareCopy *copies;
    size_t copy_count;
    const Sh2Catalog *const *ram_catalogs;
    size_t ram_catalog_count;
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    SaturnNativeDispatch *native_dispatch;
#endif
#ifdef SATURNLLR_FUNCTION_CPU
    SaturnFunctionImages functions;
    SaturnDigitalPad latched_pads[2];
    uint64_t event_clock;
    bool event_pending, function_write_fault;
#endif
    const M68kStepModule *sound_program;
    const M68kStepModule *const *additional_sound_programs;
    size_t additional_sound_program_count;
    const SaturnScspDspCatalog *dsp_catalog;
    const SaturnScuDspCatalog *scu_dsp_catalog;
    uint8_t low_ram[WORK_RAM_SIZE];
    uint8_t high_ram[WORK_RAM_SIZE];
    uint8_t backup[SATURN_BACKUP_RAM_SIZE];
#ifdef SATURNLLR_DIRECT_BOOT
    bool backup_initialized;
#endif
    uint16_t sdram_mode;
    SaturnScu scu;
    SaturnSmpc smpc;
    SaturnDigitalPad pads[2];
    SaturnPadPoll pad_poll;
    void *pad_user;
    SaturnVdp1 vdp1;
    SaturnVdp2 vdp2;
    SaturnDiscSource disc;
    SaturnCdBlock cd;
#ifdef SATURNLLR_DIRECT_BOOT
    const char *boot_error;
#endif
    SaturnCdCommandSink cd_command_sink;
    void *cd_command_user;
    SaturnScsp sound;
    SaturnAudioSink audio_sink;
    void *audio_user;
    bool sound_irq_line, slave_running, vblank, master_nmi;
    unsigned video_target_width, video_target_height;
    unsigned video_margin_320, video_margin_352;
    bool wide_quad_x;
#ifdef SATURNLLR_FRT_WAIT_HLE
    bool slave_frt_wait;
#endif
    unsigned last_cpu;
    uint64_t frames;
#ifdef SATURNLLR_BOARD_DEADLINES
    uint64_t board_deadline;
    uint32_t master_irq_ready;
    uint8_t master_irq_priority, master_irq_vector;
#endif
    SaturnScuDspResult scu_dsp_status;
    SaturnCpu cpu[2];
    SaturnBusFault fault;
    SaturnProfiler *profile;
    SaturnExecutionMap *execution;
};

static bool slave_scheduled(const SaturnMachine *machine)
{
#ifdef SATURNLLR_FRT_WAIT_HLE
    if (machine->slave_frt_wait)
        return false;
#endif
    return machine->slave_running;
}

static bool external_address(uint32_t address, uint32_t *physical)
{
    *physical = address & UINT32_C(0x07ffffff);
    const uint32_t area = address ^ *physical;
    return area == 0 || area == UINT32_C(0x20000000);
}

static const uint8_t *rom_address(const SaturnMachine *machine, uint32_t physical)
{
    return physical < 0x00100000 ? machine->bios + (physical & (SATURN_BIOS_SIZE - 1)) : NULL;
}

static uint8_t *work_ram(SaturnMachine *machine, uint32_t physical)
{
    if (physical >= 0x00200000 && physical < 0x00400000)
        return machine->low_ram + (physical & (WORK_RAM_SIZE - 1));
    if (physical >= 0x06000000)
        return machine->high_ram + (physical & (WORK_RAM_SIZE - 1));
    return NULL;
}

#ifdef SATURNLLR_FRT_WAIT_HLE
typedef struct {
    uint64_t rounds;
    unsigned part;
} FrtPollProgress;

static FrtPollProgress frt_poll_progress(uint64_t clocks)
{
    /* MOV, AND and TST take one clock each. The taken BT takes three. */
    FrtPollProgress progress = {clocks / 6, (unsigned)(clocks % 6)};
    if (progress.part > 3) {
        ++progress.rounds;
        progress.part = 0;
    }
    return progress;
}

static void wake_slave_wait(SaturnMachine *machine, uint64_t clocks)
{
    if (!machine->slave_frt_wait)
        return;
    machine->slave_frt_wait = false;
    SaturnCpu *cpu = &machine->cpu[SATURN_SLAVE];
    const uint64_t start = cpu->stats.elapsed_clocks;
    if (clocks <= start)
        return;
    const FrtPollProgress progress = frt_poll_progress(clocks - start);
    const uint64_t last_read = start + 6 * (progress.part ? progress.rounds : progress.rounds - 1);
    uint32_t value;
    sh7604_frt_read(&cpu->frt, SH7604_FRT_BASE + 1, 1, last_read, &value);
    Sh2State *state = &cpu->context.state;
    state->r[0] = progress.part == 1 ? value : 0;
    if (progress.rounds || progress.part == 3)
        state->sr |= 1;
    state->pc += 2 * progress.part;
    const uint64_t elapsed = 6 * progress.rounds + progress.part;
    state->cycles += elapsed;
    cpu->stats.elapsed_clocks += elapsed;
    cpu->stats.hle_wait_steps += 4 * progress.rounds + progress.part;
    sh7604_bsc_advance(&cpu->bsc, elapsed);
}
#endif

static Sh2BusResult fault(SaturnCpu *cpu, uint32_t address, unsigned size, uint32_t value,
                          bool write, bool instruction)
{
    cpu->machine->fault = (SaturnBusFault){address, value, size, write, instruction};
    return SH2_BUS_FAULT;
}

static SaturnPerfBucket external_bus_bucket(uint32_t physical)
{
    if (physical < 0x05800000)
        return SATURN_PERF_BUS_SMPC;
    if (physical < 0x05a00000)
        return SATURN_PERF_BUS_CD;
    if (physical < 0x05c00000)
        return SATURN_PERF_BUS_SCSP;
    if (physical < 0x05e00000)
        return SATURN_PERF_BUS_VDP1;
    return physical < 0x05fe0000 ? SATURN_PERF_BUS_VDP2 : SATURN_PERF_BUS_SCU;
}

static bool read_internal(SaturnCpu *cpu, uint32_t address, unsigned size, bool instruction, uint32_t *value)
{
    if (sh7604_cache_array_read(&cpu->cache, address, size, value))
        return true;
    if (instruction)
        return false;
    if (address - SH7604_WATCHDOG_CONTROL < 16) {
        sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
        if (sh7604_system_read_watchdog(&cpu->system, address, size, value))
            return true;
    }
    if (address >= SH7604_SERIAL_MODE && address <= SH7604_SERIAL_RX)
        sh7604_system_advance_serial(&cpu->system, cpu->stats.elapsed_clocks);
    unsigned wait = 0;
    if (!(sh7604_cache_address_read(&cpu->cache, &cpu->system, address, size, value) ||
          sh7604_bsc_read(&cpu->bsc, address, size, value) ||
          sh7604_system_read(&cpu->system, address, size, value) ||
          sh7604_frt_read(&cpu->frt, address, size, cpu->stats.elapsed_clocks, value) ||
          sh7604_dmac_read(&cpu->dmac, address, size, value) ||
          sh7604_divu_read(&cpu->divu, address, size, cpu->stats.elapsed_clocks, value, &wait)))
        return false;
    cpu->stats.elapsed_clocks += wait;
    sh7604_bsc_advance(&cpu->bsc, wait);
    return true;
}

static Sh2BusResult read(SaturnCpu *cpu, uint32_t address, unsigned size, bool instruction, bool dma,
                         uint32_t *value)
{
    SaturnMachine *machine = cpu->machine;
    uint32_t physical;
    if (external_address(address, &physical)) {
        const uint8_t *bytes = rom_address(machine, physical);
        if (!bytes)
            bytes = work_ram(machine, physical);
        if (bytes) {
            if (address == physical && sh7604_cache_read(&cpu->cache, &cpu->system,
                    address, size, instruction, bytes - (address & 15), value))
                return SH2_BUS_OK;
            *value = saturn_read_be(bytes, size);
            return SH2_BUS_OK;
        }
        if (!instruction && physical >= 0x00180000 && physical < 0x00200000) {
            *value = 0;
            for (unsigned i = 0; i < size; ++i, ++physical) {
                const unsigned index = (physical >> 1) & (SATURN_BACKUP_RAM_SIZE - 1);
                *value = (*value << 8) | ((physical & 1) ? machine->backup[index] : 0xff);
            }
            return SH2_BUS_OK;
        }
        if (!instruction && physical >= 0x02000000 && physical < 0x05000000) {
            /* No cartridge drives the data lines on A-bus CS0 and CS1. */
            *value = UINT32_MAX >> (32 - 8 * size);
            return SH2_BUS_OK;
        }
        if (!instruction) {
            SaturnProfiler *profile = machine->profile;
            const SaturnPerfBucket bucket = external_bus_bucket(physical), parent = profile->bucket;
            saturn_profile_bucket(profile, bucket);
#if defined(SATURNLLR_BLOCK_AUDIO) && !defined(SATURNLLR_FUNCTION_CPU)
            if (bucket == SATURN_PERF_BUS_SCSP && cpu->stats.elapsed_clocks > machine->sound.last_clock)
                saturn_scsp_advance(&machine->sound, cpu->stats.elapsed_clocks);
#endif
            const bool ok = saturn_smpc_read(&machine->smpc, physical, size, value) ||
                            saturn_cd_read(&machine->cd, physical, size, value) ||
                            saturn_scsp_read(&machine->sound, physical, size, value) ||
                            saturn_vdp1_read(&machine->vdp1, physical, size, value) ||
#ifdef SATURNLLR_FUNCTION_CPU
                            saturn_vdp2_read_at(&machine->vdp2, physical, size, cpu->stats.elapsed_clocks, value) ||
#else
                            saturn_vdp2_read(&machine->vdp2, physical, size, value) ||
#endif
                            saturn_scu_read(&machine->scu, physical, size, value);
            saturn_profile_bucket(profile, parent);
            if (ok) {
                ++profile->live.mmio[bucket - SATURN_PERF_BUS_SMPC];
                if (!dma && physical >= 0x05c80000 && physical < 0x05d00000)
                    ++profile->live.vdp1_framebuffer_reads;
                return SH2_BUS_OK;
            }
        }
    } else {
        SaturnProfiler *profile = machine->profile;
        const SaturnPerfBucket parent = profile->bucket;
        saturn_profile_bucket(profile, SATURN_PERF_BUS_SH2);
        const bool ok = read_internal(cpu, address, size, instruction, value);
        saturn_profile_bucket(profile, parent);
        if (ok) {
            ++profile->live.mmio[SATURN_PERF_BUS_SH2 - SATURN_PERF_BUS_SMPC];
            return SH2_BUS_OK;
        }
    }
    return fault(cpu, address, size, 0, false, instruction);
}

static Sh2BusResult read_data(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    return read(user, address, size, false, false, value);
}

static Sh2BusResult fetch_word(void *user, uint32_t address, uint16_t *word)
{
    uint32_t value;
    Sh2BusResult result = read(user, address, 2, true, false, &value);
    if (result == SH2_BUS_OK) {
        *word = (uint16_t)value;
#ifdef SATURNLLR_SH2_INTERPRETER
        SaturnCpu *cpu = user;
        cpu->fetched_pc = address;
        cpu->fetched_word = *word;
#endif
    }
    return result;
}

#ifdef SATURNLLR_FRT_WAIT_HLE
static bool park_slave_wait(SaturnMachine *machine, SaturnCpu *cpu)
{
    const Sh2Context *context = &cpu->context;
    const Sh2State *state = &context->state;
    const uint32_t pc = state->pc;
    uint32_t physical;
    if (!external_address(pc, &physical) || physical < 0x06000000 || (pc & 15) > 8 || (pc & 1) ||
        (state->sr & 0xf0) != 0xf0 || state->delay_pending || state->irq_inhibit ||
        context->mac_opcode || context->byte_write_opcode || (cpu->dmac.operation & 1) ||
        (cpu->frt.status & 0x80))
        return false;

    /* MOV.B @Rm,R0; AND #$80,R0; TST R0,R0; BT to the start. */
    uint16_t words[4];
    if (fetch_word(cpu, pc, &words[0]) != SH2_BUS_OK || (words[0] & 0xff0f) != 0x6000 || !(words[0] & 0xf0) ||
        state->r[(words[0] >> 4) & 15] != SH7604_FRT_BASE + 1)
        return false;
    static const uint16_t tail[] = {0xc980, 0x2008, 0x89fb};
    for (unsigned i = 1; i < 4; ++i) {
        if (fetch_word(cpu, pc + 2 * i, &words[i]) != SH2_BUS_OK || words[i] != tail[i - 1])
            return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
        size_t catalog = 0;
        while (catalog < machine->ram_catalog_count &&
               !sh2_native_lookup(machine->ram_catalogs[catalog], physical + 2 * i, words[i]))
            ++catalog;
        if (catalog == machine->ram_catalog_count)
            return false;
    }
    machine->slave_frt_wait = true;
    return true;
}
#endif

static bool write_internal(SaturnCpu *cpu, uint32_t address, unsigned size, uint32_t value)
{
    unsigned wait = 0;
    if (address - SH7604_WATCHDOG_CONTROL < 16) {
        sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
        if (sh7604_system_write_watchdog(&cpu->system, address, size, value))
            return true;
    }
    if (address >= SH7604_SERIAL_MODE && address <= SH7604_SERIAL_RX)
        sh7604_system_advance_serial(&cpu->system, cpu->stats.elapsed_clocks);
    if (sh7604_cache_address_write(&cpu->cache, &cpu->system, address, size, value) ||
        sh7604_bsc_write(&cpu->bsc, address, size, value) ||
        sh7604_cache_purge_write(&cpu->cache, address, size) ||
        sh7604_cache_array_write(&cpu->cache, address, size, value) ||
        sh7604_frt_write(&cpu->frt, address, size, cpu->stats.elapsed_clocks, value) ||
        sh7604_dmac_write(&cpu->dmac, address, size, value) ||
        sh7604_divu_write(&cpu->divu, address, size, cpu->stats.elapsed_clocks, value, &wait)) {
        cpu->stats.elapsed_clocks += wait;
        sh7604_bsc_advance(&cpu->bsc, wait);
        return true;
    }
    const Sh7604SystemWrite system = sh7604_system_write(&cpu->system, address, size, value);
    if (system == SH7604_SYSTEM_CACHE_PURGE)
        sh7604_cache_purge(&cpu->cache);
    if (system != SH7604_SYSTEM_UNMAPPED)
        return true;
    uint16_t mode;
    if (sh7604_sdram_mode_write(address, size, &mode)) {
        cpu->machine->sdram_mode = mode;
        return true;
    }
    return false;
}

static Sh2BusResult write_data(void *user, uint32_t address, unsigned size, uint32_t value)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    uint32_t physical;
    if (external_address(address, &physical)) {
        uint8_t *bytes = work_ram(machine, physical);
        if (bytes) {
#ifdef SATURNLLR_FUNCTION_CPU
            const unsigned bank = physical >= 0x06000000;
            const uint32_t offset = physical & (WORK_RAM_SIZE - 1);
            for (unsigned i = 0; i < size; ++i) {
                if (saturn_function_code_word(&machine->functions, bank, offset + i) &&
                    bytes[i] != (uint8_t)(value >> (8 * (size - i - 1)))) {
                    /* Valid code writes invalidate this native execution
                       snapshot. Continue from architectural state on the
                       counted interpreter rather than reject the write. */
                    machine->function_write_fault |= saturn_function_images_invalidate(
                        &machine->functions, bank, offset, size);
                    break;
                }
            }
#endif
#ifdef SATURNLLR_FRT_WAIT_HLE
            if (machine->slave_frt_wait) {
                const uint32_t mask = WORK_RAM_SIZE - 1;
                const uint32_t pc = machine->cpu[SATURN_SLAVE].context.state.pc;
                if (physical >= 0x06000000 && (physical & mask) + size > (pc & mask) &&
                    (physical & mask) < (pc & mask) + 8)
                    wake_slave_wait(machine, cpu->stats.elapsed_clocks);
            }
#endif
            saturn_write_be(bytes, size, value);
            if (address == physical)
                sh7604_cache_write(&cpu->cache, &cpu->system, address, size, value);
            return SH2_BUS_OK;
        }
        if (physical >= 0x00180000 && physical < 0x00200000) {
            for (unsigned i = size; i != 0; --i) {
                const uint32_t lane = physical + i - 1;
                if (lane & 1) {
                    machine->backup[(lane >> 1) & (SATURN_BACKUP_RAM_SIZE - 1)] = (uint8_t)value;
#ifdef SATURNLLR_DIRECT_BOOT
                    machine->backup_initialized = true;
#endif
                }
                value >>= 8;
            }
            return SH2_BUS_OK;
        }
        if (physical >= 0x02000000 && physical < 0x05000000)
            return SH2_BUS_OK; /* The empty slot has no storage or registers. */
        if (size == 2 && (physical == 0x01000000 || physical == 0x01800000)) {
            const unsigned target = physical == 0x01000000 ? SATURN_SLAVE : SATURN_MASTER;
            SaturnCpu *receiver = &machine->cpu[target];
            if (target == SATURN_MASTER || machine->slave_running) {
#ifdef SATURNLLR_FRT_WAIT_HLE
                if (target == SATURN_SLAVE)
                    wake_slave_wait(machine, cpu->stats.elapsed_clocks);
#endif
                const uint64_t clocks = receiver->stats.elapsed_clocks > cpu->stats.elapsed_clocks ?
                                        receiver->stats.elapsed_clocks : cpu->stats.elapsed_clocks;
                sh7604_frt_capture_pulse(&receiver->frt, clocks);
            }
            return SH2_BUS_OK;
        }
        SaturnProfiler *profile = machine->profile;
        const SaturnPerfBucket bucket = external_bus_bucket(physical), parent = profile->bucket;
        saturn_profile_bucket(profile, bucket);
#if defined(SATURNLLR_BLOCK_AUDIO) && !defined(SATURNLLR_FUNCTION_CPU)
        if (bucket == SATURN_PERF_BUS_SCSP && cpu->stats.elapsed_clocks > machine->sound.last_clock)
            saturn_scsp_advance(&machine->sound, cpu->stats.elapsed_clocks);
#endif
        const bool ok = saturn_smpc_write(&machine->smpc, physical, size, value, cpu->stats.elapsed_clocks) ||
                        saturn_cd_write(&machine->cd, physical, size, value, cpu->stats.elapsed_clocks) ||
                        saturn_scsp_write(&machine->sound, physical, size, value) ||
                        saturn_vdp1_write(&machine->vdp1, physical, size, value, cpu->stats.elapsed_clocks) ||
                        saturn_vdp2_write(&machine->vdp2, physical, size, value) ||
                        saturn_scu_write(&machine->scu, physical, size, value);
        saturn_profile_bucket(profile, parent);
        if (ok) {
            ++profile->live.mmio[bucket - SATURN_PERF_BUS_SMPC];
            if (physical >= 0x05f80000 && physical < 0x05fc0000 &&
                !machine->vblank && (machine->vdp2.tvmd & 0x8000))
                ++profile->live.vdp2_visible_register_writes;
#ifdef SATURNLLR_BOARD_DEADLINES
            machine->board_deadline = 0;
#endif
#ifdef SATURNLLR_FUNCTION_CPU
            machine->event_pending = true;
#endif
            return SH2_BUS_OK;
        }
    } else {
        SaturnProfiler *profile = machine->profile;
        const SaturnPerfBucket parent = profile->bucket;
        saturn_profile_bucket(profile, SATURN_PERF_BUS_SH2);
        const bool ok = write_internal(cpu, address, size, value);
        saturn_profile_bucket(profile, parent);
        if (ok) {
            ++profile->live.mmio[SATURN_PERF_BUS_SH2 - SATURN_PERF_BUS_SMPC];
            return SH2_BUS_OK;
        }
    }
    return fault(cpu, address, size, value, true, false);
}

SaturnMachine *saturn_machine_create(const uint8_t *bios, size_t size, const Sh2Catalog *firmware,
                                     const SaturnFirmwareCopy *copies, size_t copy_count)
{
    if (!bios || size != SATURN_BIOS_SIZE || (!copies && copy_count))
        return NULL;
    for (size_t i = 0; i < copy_count; ++i) {
        const SaturnFirmwareCopy copy = copies[i];
        if (!copy.size || ((copy.ram_base | copy.rom_offset | copy.size) & 1) ||
            copy.rom_offset >= size || copy.size > size - copy.rom_offset ||
            copy.ram_base < 0x06000000 || copy.ram_base >= 0x06100000 ||
            copy.size > 0x06100000 - copy.ram_base)
            return NULL;
    }
    SaturnMachine *machine = calloc(1, sizeof(*machine));
    if (machine) {
        machine->profile = calloc(1, sizeof(*machine->profile));
        machine->execution = calloc(1, sizeof(*machine->execution));
        if (!machine->profile || !machine->execution) {
            free(machine->profile);
            free(machine->execution);
            free(machine);
            return NULL;
        }
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
        machine->native_dispatch = saturn_native_dispatch_create(firmware, copies, copy_count, NULL, 0);
        if (!machine->native_dispatch) {
            free(machine->profile);
            free(machine->execution);
            free(machine);
            return NULL;
        }
#endif
        machine->bios = bios;
        machine->firmware = firmware;
        machine->copies = copies;
        machine->copy_count = copy_count;
        machine->pads[0].connected = true;
    }
    return machine;
}

void saturn_machine_destroy(SaturnMachine *machine)
{
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    if (machine)
        saturn_native_dispatch_destroy(machine->native_dispatch);
#endif
    if (machine) {
#ifdef SATURNLLR_FUNCTION_CPU
        for (unsigned i = 0; i < 2; ++i)
            saturn_function_fiber_destroy(machine->cpu[i].fiber);
        free(machine->functions.binding);
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
        saturn_scsp_release_code(&machine->sound);
#endif
#ifndef SATURNLLR_GPU_VIDEO
        free(machine->vdp1.wide_frames);
#endif
        free(machine->profile);
        free(machine->execution);
    }
    free(machine);
}

static uint8_t *mod_memory(SaturnMachine *machine, uint64_t address, size_t size, bool *sound)
{
    *sound = false;
    if (address > UINT32_MAX || size > WORK_RAM_SIZE)
        return NULL;
    uint32_t physical;
    if (!external_address((uint32_t)address, &physical))
        return NULL;
    const uint32_t offset = physical & (WORK_RAM_SIZE - 1);
    if (((physical >= 0x00200000 && physical < 0x00400000) ||
         physical >= 0x06000000) && size <= WORK_RAM_SIZE - offset)
        return work_ram(machine,physical);
    const unsigned sound_capacity = saturn_scsp_ram_capacity(&machine->sound);
    const unsigned sound_offset = (physical - SATURN_SCSP_BASE) & (sound_capacity-1);
    if (physical >= SATURN_SCSP_BASE && physical < SATURN_SCSP_BASE+0x100000 &&
        size <= sound_capacity - sound_offset) {
        *sound = true;
        return machine->sound.ram + sound_offset;
    }
    return NULL;
}

bool saturn_machine_mod_begin(SaturnMachine *machine)
{
    if (!machine || machine->mod_transaction)
        return false;
    machine->mod_transaction = true;
    return true;
}

void saturn_machine_mod_finish(SaturnMachine *machine, bool committed)
{
    /* Rollback restores bytes, but invalidated bindings stay lazy. Keep the
       pending safepoint so live fibers cannot outlast the rebuilt guard. */
    (void)committed;
    machine->mod_transaction = false;
}

bool saturn_machine_mod_read(SaturnMachine *machine, uint64_t address, uint8_t *out, size_t size)
{
    bool sound;
    uint8_t *bytes = machine ? mod_memory(machine,address,size,&sound) : NULL;
    if (!bytes || (!out && size)) return false;
    memcpy(out,bytes,size);
    return true;
}

bool saturn_machine_mod_write(SaturnMachine *machine, uint64_t address, const uint8_t *input, size_t size)
{
    bool sound;
    uint8_t *bytes = machine ? mod_memory(machine,address,size,&sound) : NULL;
    if (!bytes || !machine->mod_transaction || (!input && size)) return false;
#ifdef SATURNLLR_FUNCTION_CPU
    if (!sound) {
        uint32_t physical;
        external_address((uint32_t)address, &physical);
        const unsigned bank = physical >= 0x06000000;
        const uint32_t offset = physical & (WORK_RAM_SIZE - 1);
        for (size_t i = 0; i < size; ++i) {
            if (bytes[i] != input[i] && saturn_function_code_word(&machine->functions, bank, offset + (uint32_t)i))
                machine->function_write_fault |= saturn_function_images_invalidate(
                    &machine->functions, bank, offset + (uint32_t)i, 1);
        }
    }
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
    if (sound) {
        for (size_t i=0;i<size;++i)
            saturn_scsp_store_ram(&machine->sound,(unsigned)(bytes-machine->sound.ram+i),1,input[i]);
    } else
#endif
        memcpy(bytes,input,size);
    if (!sound) {
        for (unsigned i=0;i<2;++i)
            sh7604_cache_purge(&machine->cpu[i].cache);
    }
    return true;
}

#ifdef SATURNLLR_FUNCTION_CPU
bool saturn_machine_set_function_code(SaturnMachine *machine, const Sh2FunctionCode *const *code, size_t count)
{
    if (machine->cpu[SATURN_MASTER].fiber || machine->cpu[SATURN_SLAVE].fiber)
        return false;
    return saturn_function_images_set(&machine->functions, code, count);
}

bool saturn_machine_set_function_handoffs(SaturnMachine *machine, const SaturnFunctionHandoff *handoffs, size_t count)
{
    if (machine->cpu[SATURN_MASTER].fiber || machine->cpu[SATURN_SLAVE].fiber)
        return false;
    return saturn_function_handoffs_set(&machine->functions, handoffs, count);
}
#endif

#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
void saturn_machine_set_sh2_miss_sink(SaturnMachine *machine, SaturnSh2MissSink sink, void *user)
{
    machine->miss_sink = sink;
    machine->miss_user = user;
}
#endif

static void reset_sprite_video(SaturnVdp1 *video)
{
    SaturnProfiler *profile = video->profile;
#ifdef SATURNLLR_GPU_VIDEO
    const SaturnGpuVideoOps *gpu = video->gpu;
    void *user = video->gpu_user;
    saturn_vdp1_power_on(video);
    video->gpu = gpu;
    video->gpu_user = user;
    if (gpu)
        gpu->reset(user);
#else
    uint8_t *wide_frames = video->wide_frames;
    const bool wide_timing = video->wide_timing;
    saturn_vdp1_power_on(video);
    video->wide_frames = wide_frames;
    video->wide_timing = wide_timing;
    if (wide_frames)
        memset(wide_frames, 0, 2 * SATURN_VDP1_WIDE_FRAME_SIZE);
#endif
    video->profile = profile;
}

bool saturn_machine_set_sound_program(SaturnMachine *machine, const M68kStepModule *program)
{
    if (program && !m68k_step_module_valid(program))
        return false;
    machine->sound_program = program;
    return true;
}

bool saturn_machine_set_additional_sound_programs(SaturnMachine *machine, const M68kStepModule *const *programs,
                                                 size_t count)
{
    if (count && !programs)
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (!m68k_step_module_valid(programs[i]))
            return false;
    }
    machine->additional_sound_programs = programs;
    machine->additional_sound_program_count = count;
    return true;
}

bool saturn_machine_set_dsp_catalog(SaturnMachine *machine, const SaturnScspDspCatalog *catalog)
{
    if (!saturn_scsp_dsp_catalog_valid(catalog))
        return false;
    machine->dsp_catalog = catalog;
    return true;
}

bool saturn_machine_set_scu_dsp_catalog(SaturnMachine *machine, const SaturnScuDspCatalog *catalog)
{
    if (catalog && !saturn_scu_dsp_catalog_valid(catalog))
        return false;
    machine->scu_dsp_catalog = catalog;
    return true;
}

bool saturn_machine_set_disc_layout(SaturnMachine *machine, const SaturnDiscLayout *layout)
{
    const SaturnDiscSource source = {.layout = layout ? *layout : (SaturnDiscLayout){0}};
    return saturn_machine_set_disc(machine, layout ? &source : NULL);
}

bool saturn_machine_set_disc(SaturnMachine *machine, const SaturnDiscSource *source)
{
    if (!source) {
        machine->disc = (SaturnDiscSource){0};
        return true;
    }
    const SaturnDiscLayout *layout = &source->layout;
#ifdef SATURNLLR_DIRECT_DISC
    if (source->read_sector && !source->view_sector)
        return false;
#endif
    if (!layout->track_count || layout->track_count > SATURN_CD_MAX_TRACKS ||
        layout->leadout_fad > 0xffffff)
        return false;
    for (unsigned i = 0; i < layout->track_count; ++i) {
        if (layout->start_fad[i] < SATURN_CD_FAD_OFFSET || layout->start_fad[i] >= layout->leadout_fad ||
            (i && layout->start_fad[i] <= layout->start_fad[i - 1]))
            return false;
    }
    machine->disc = *source;
    return true;
}

void saturn_machine_set_cd_command_sink(SaturnMachine *machine, SaturnCdCommandSink sink, void *user)
{
    machine->cd_command_sink = machine->cd.command_sink = sink;
    machine->cd_command_user = machine->cd.command_user = user;
}

bool saturn_machine_set_digital_pad(SaturnMachine *machine, unsigned port, bool connected,
                                    uint16_t pressed)
{
    if (port < 1 || port > 2 || (pressed & 7))
        return false;
    machine->pads[port - 1] = (SaturnDigitalPad){.connected = connected, .pressed = pressed};
    return true;
}

void saturn_machine_set_pad_poll(SaturnMachine *machine, SaturnPadPoll poll, void *user)
{
    machine->pad_poll = machine->smpc.pad_poll = poll;
    machine->pad_user = machine->smpc.pad_user = user;
}

uint64_t saturn_machine_pad_polls(const SaturnMachine *machine)
{
    return machine->smpc.pad_polls;
}

void saturn_machine_set_audio_sink(SaturnMachine *machine, SaturnAudioSink sink, void *user)
{
    machine->audio_sink = machine->sound.audio_sink = sink;
    machine->audio_user = machine->sound.audio_user = user;
}

bool saturn_machine_set_ram_catalogs(SaturnMachine *machine, const Sh2Catalog *const *catalogs,
                                     size_t count)
{
    if (!catalogs && count)
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (!catalogs[i] || (catalogs[i]->count && !catalogs[i]->entries))
            return false;
    }
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    SaturnNativeDispatch *const dispatch = saturn_native_dispatch_create(machine->firmware, machine->copies,
                                                                         machine->copy_count, catalogs, count);
    if (!dispatch)
        return false;
    saturn_native_dispatch_destroy(machine->native_dispatch);
    machine->native_dispatch = dispatch;
#endif
    machine->ram_catalogs = catalogs;
    machine->ram_catalog_count = count;
    return true;
}

static void cd_audio(void *user, int16_t stereo[2])
{
    saturn_cd_audio_sample(user, stereo);
}

static bool scu_dma_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    return read(user, address | 0x20000000, size, false, true, value) == SH2_BUS_OK;
}

static bool scu_dma_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    if (address >= 0x05fe0000 && address < 0x06000000)
        return false; /* The DMA destination cannot be the SCU's own registers. */
    return write_data(user, address | 0x20000000, size, value) == SH2_BUS_OK;
}

#ifdef SATURNLLR_FUNCTION_CPU
static uint8_t *ram_copy_destination(SaturnMachine *machine, uint32_t source,
                                     uint32_t destination, uint32_t bytes)
{
    uint8_t *to = work_ram(machine, destination);
    const unsigned offset = destination & (WORK_RAM_SIZE - 1);
    if (!to || bytes > WORK_RAM_SIZE - offset)
        return NULL;
    const unsigned bank = destination >= 0x06000000;
    if (bank == (source >= 0x06000000)) {
        const unsigned read_offset = source & (WORK_RAM_SIZE - 1);
        /* Forward copies of overlapping ranges can read earlier stores. */
        if (read_offset < offset + bytes && offset < read_offset + bytes)
            return NULL;
    }
    for (unsigned i = offset >> 4; i <= (offset + bytes - 1) >> 4; ++i)
        if (machine->functions.wram[bank][i])
            return NULL;
    return to;
}

static bool scu_dma_copy(void *user, uint32_t source, uint32_t destination, uint32_t bytes)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    const uint8_t *from = work_ram(machine, source);
    if (!from || bytes > WORK_RAM_SIZE - (source & (WORK_RAM_SIZE - 1)))
        return false;

    uint8_t *to = work_ram(machine, destination);
    if (to) {
        to = ram_copy_destination(machine, source, destination, bytes);
        if (!to)
            return false;
    } else if (destination - 0x05c00000 < sizeof(machine->vdp1.vram) &&
               bytes <= sizeof(machine->vdp1.vram) - (destination - 0x05c00000)) {
        to = machine->vdp1.vram + (destination - 0x05c00000);
#ifdef SATURNLLR_GPU_VIDEO
        saturn_vdp1_mark_vram(&machine->vdp1, destination - 0x05c00000, bytes);
#endif
        machine->profile->live.mmio[SATURN_PERF_BUS_VDP1 - SATURN_PERF_BUS_SMPC] += bytes / 2;
    } else if (destination - 0x05e00000 < 0x100000) {
        const unsigned offset = destination & (sizeof(machine->vdp2.vram) - 1);
        if (bytes > sizeof(machine->vdp2.vram) - offset)
            return false;
        to = machine->vdp2.vram + offset;
#ifdef SATURNLLR_GPU_VIDEO
        saturn_vdp2_mark_vram(&machine->vdp2, offset, bytes);
#endif
        machine->profile->live.mmio[SATURN_PERF_BUS_VDP2 - SATURN_PERF_BUS_SMPC] += bytes / 2;
    } else {
        return false;
    }
    memcpy(to, from, bytes);
    return true;
}
#endif

static void reset_cpu(SaturnCpu *cpu, bool slave, uint64_t clocks)
{
#ifdef SATURNLLR_FUNCTION_CPU
    saturn_function_fiber_destroy(cpu->fiber);
    cpu->fiber = NULL;
    cpu->function = (Sh2FunctionContext){0};
    cpu->result = SH2_STEP_OK;
    cpu->dispatch_resume = false;
    cpu->interpreter_fallback = false;
    cpu->stats.in_fallback = false;
#endif
    static const Sh2Bus bus = {read_data, write_data, fetch_word};
    sh2_init(&cpu->context, &bus, cpu);
    sh7604_bsc_power_on(&cpu->bsc, slave);
    sh7604_system_power_on(&cpu->system);
    sh7604_frt_power_on(&cpu->frt);
    cpu->cache = (Sh7604Cache){0};
    cpu->divu = (Sh7604Divu){0};
    cpu->dmac = (Sh7604Dmac){0};
    cpu->stats.elapsed_clocks = cpu->frt.cycles = clocks;
}

Sh2StepResult saturn_machine_power_on(SaturnMachine *machine)
{
    saturn_profile_reset(machine->profile);
    memset(machine->execution, 0, sizeof(*machine->execution));
    memset(machine->low_ram, 0, sizeof(machine->low_ram));
    memset(machine->high_ram, 0, sizeof(machine->high_ram));
#ifdef SATURNLLR_FUNCTION_CPU
    for (unsigned i = 0; i < 2; ++i)
        saturn_function_fiber_destroy(machine->cpu[i].fiber);
    saturn_function_images_reset(&machine->functions);
    memcpy(machine->latched_pads, machine->pads, sizeof(machine->pads));
    machine->event_clock = 0;
    machine->event_pending = true;
    machine->function_write_fault = false;
#endif
    memset(machine->cpu, 0, sizeof(machine->cpu));
    machine->sdram_mode = 0;
    saturn_scu_power_on(&machine->scu);
    machine->scu.dsp.catalog = machine->scu_dsp_catalog;
    machine->scu_dsp_status = SATURN_SCU_DSP_OK;
#ifdef SATURNLLR_BLOCK_AUDIO
    saturn_scsp_release_code(&machine->sound);
#endif
    saturn_scsp_power_on(&machine->sound, machine->sound_program);
    machine->sound.profile = machine->profile;
    machine->sound.additional_programs = machine->additional_sound_programs;
    machine->sound.additional_program_count = machine->additional_sound_program_count;
    machine->sound.dsp_catalog = machine->dsp_catalog;
    machine->sound.audio_sink = machine->audio_sink;
    machine->sound.audio_user = machine->audio_user;
    if (machine->disc.read_sector) {
        machine->sound.external_source = cd_audio;
        machine->sound.external_user = &machine->cd;
    }
    machine->sound_irq_line = false;
    machine->slave_running = machine->vblank = machine->master_nmi = false;
#ifdef SATURNLLR_FRT_WAIT_HLE
    machine->slave_frt_wait = false;
#endif
    machine->last_cpu = SATURN_MASTER;
    machine->frames = 0;
#ifdef SATURNLLR_BOARD_DEADLINES
    machine->board_deadline = 0;
    machine->master_irq_ready = 0;
    machine->master_irq_priority = machine->master_irq_vector = 0;
#endif
    saturn_cd_reset(&machine->cd, machine->disc.layout.track_count ? &machine->disc : NULL);
    machine->cd.profile = machine->profile;
    machine->cd.command_sink = machine->cd_command_sink;
    machine->cd.command_user = machine->cd_command_user;
    saturn_smpc_power_on(&machine->smpc);
    machine->smpc.pad_poll = machine->pad_poll;
    machine->smpc.pad_user = machine->pad_user;
    reset_sprite_video(&machine->vdp1);
    machine->vdp1.profile = machine->profile;
    saturn_vdp2_power_on(&machine->vdp2);
    machine->vdp2.profile = machine->profile;
    machine->fault = (SaturnBusFault){0};
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &machine->cpu[i];
        cpu->machine = machine;
        reset_cpu(cpu, i == SATURN_SLAVE, 0);
    }
#ifdef SATURNLLR_DIRECT_BOOT
    machine->boot_error = NULL;
    if (machine->disc.layout.track_count) {
        machine->boot_error = saturn_boot_direct(&machine->disc, machine->bios, machine->high_ram,
                                                &machine->cpu[SATURN_MASTER].context.state);
        if (machine->boot_error)
            return SH2_STEP_UNSUPPORTED;
        if (!machine->backup_initialized) {
            /* The firmware prepares a new internal backup device during setup. */
            static const char format[] = "BackUpRam Format";
            for (unsigned i = 0; i < 4; ++i)
                memcpy(machine->backup + i * (sizeof(format) - 1), format, sizeof(format) - 1);
            machine->backup_initialized = true;
        }
        machine->scu.irq_mask = UINT32_MAX;
        machine->scu.sdram_select = 1;
        /* The RAM vector table uses the numbers supplied by the SCU. The
           SH-2 reset mode uses priority-derived autovectors instead. */
        sh7604_system_write(&machine->cpu[SATURN_MASTER].system, SH7604_INTERRUPT_CONTROL, 2, 1);
        saturn_cd_boot_ready(&machine->cd);
        return SH2_STEP_OK;
    }
#endif
    /* SMPC holds the slave in reset at power-on. */
    return sh2_power_on(&machine->cpu[SATURN_MASTER].context);
}

const char *saturn_machine_boot_error(const SaturnMachine *machine)
{
#ifdef SATURNLLR_DIRECT_BOOT
    return machine->boot_error;
#else
    (void)machine;
    return NULL;
#endif
}

#ifdef SATURNLLR_BOARD_DEADLINES
static void refresh_master_irq(SaturnMachine *machine)
{
    const uint32_t ready = machine->scu.irq_pending & ~machine->scu.irq_mask;
    if (ready != machine->master_irq_ready) {
        uint8_t vector = 0;
        machine->master_irq_ready = ready;
        machine->master_irq_priority = (uint8_t)saturn_scu_interrupt(&machine->scu, &vector);
        machine->master_irq_vector = vector;
    }
}
#endif

static void record_control_transfer(SaturnExecutionMap *map, uint32_t pc, uint16_t word, uint32_t target)
{
    unsigned kind;
    switch (word & 0xf0ff) {
    case 0x400b: case 0x0003: kind = SATURN_EXEC_INDIRECT_CALL; break;
    case 0x402b: case 0x0023: kind = SATURN_EXEC_INDIRECT_JUMP; break;
    case 0x000b: case 0x002b: kind = SATURN_EXEC_RETURN; break;
    default:
        if ((word & 0xf000) != 0xb000)
            return;
        kind = SATURN_EXEC_CALL;
    }
    saturn_execution_target(map, pc, target, kind, word);
}

static Sh2StepResult step_cpu(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2Context *context = &cpu->context;
    SaturnProfiler *profile = machine->profile;
    if (cpu->system.watchdog_deadline && cpu->stats.elapsed_clocks >= cpu->system.watchdog_deadline) {
        const Sh7604WatchdogEvent event = sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
        if (event != SH7604_WATCHDOG_NONE) {
            const uint8_t reset_status = cpu->system.watchdog_reset;
            reset_cpu(cpu, index == SATURN_SLAVE, cpu->stats.elapsed_clocks);
            cpu->system.watchdog_reset = reset_status;
            if (event == SH7604_WATCHDOG_MANUAL_RESET) {
                context->state.pc = saturn_read_be(machine->bios + 8, 4);
                context->state.r[15] = saturn_read_be(machine->bios + 12, 4);
                context->state.sr = 0xf0;
            } else {
                const Sh2StepResult result = sh2_power_on(context);
                if (result != SH2_STEP_OK)
                    return result;
            }
        }
    }
    uint8_t external_vector = 0;
    unsigned priority;
    if (index == SATURN_MASTER) {
#ifdef SATURNLLR_BOARD_DEADLINES
        priority = machine->master_irq_priority;
        external_vector = machine->master_irq_vector;
#else
        priority = saturn_scu_interrupt(&machine->scu, &external_vector);
#endif
    } else {
        priority = machine->vblank ? 6 : machine->vdp2.hblank ? 2 : 0;
        external_vector = (uint8_t)(machine->vblank ? 0x43 : 0x41);
    }
    uint8_t vector = (cpu->system.interrupt_control & 1) ? external_vector : (uint8_t)(0x40 + priority / 2);
    bool internal_irq = false;
    const unsigned watchdog_priority = (cpu->system.interrupt_priority_a >> 4) & 15;
    if ((cpu->system.watchdog_control & 0x80) && watchdog_priority > priority) {
        priority = watchdog_priority;
        vector = (uint8_t)(cpu->system.interrupt_vectors[4] >> 8);
        internal_irq = true;
    }
    const unsigned timer_priority = (cpu->system.interrupt_priority_b >> 8) & 15;
    const unsigned timer_flags = timer_priority > priority ?
                                 sh7604_frt_interrupt_flags(&cpu->frt, cpu->stats.elapsed_clocks) : 0;
    if (timer_flags) {
        priority = timer_priority;
        vector = (uint8_t)((timer_flags & 0x80) ? cpu->system.interrupt_vectors[2] >> 8 :
                           (timer_flags & 0x0c) ? cpu->system.interrupt_vectors[2] & 127 :
                           cpu->system.interrupt_vectors[3] >> 8);
        internal_irq = true;
    }
    const bool standby = context->state.sleeping && (cpu->system.standby_control & 0x80);
    const bool nmi = index == SATURN_MASTER && machine->master_nmi;
    if (nmi) {
        priority = 16;
        vector = 11;
        internal_irq = true;
    } else if (standby) {
        priority = 0;
    }
    if (context->interrupt_stage || (priority && sh2_interrupt_ready(context, priority))) {
        if (!context->interrupt_stage && index == SATURN_MASTER && !internal_irq) {
            saturn_scu_ack_interrupt(&machine->scu, external_vector);
#ifdef SATURNLLR_BOARD_DEADLINES
            refresh_master_irq(machine);
#endif
        }
        const uint64_t before_irq = context->state.cycles;
        const uint32_t interrupted_pc = context->state.pc;
        const Sh2StepResult irq = sh2_interrupt(context, priority, vector);
        if (irq != SH2_STEP_OK)
            return irq;
        saturn_execution_target(machine->execution, interrupted_pc, context->state.pc, SATURN_EXEC_INTERRUPT, 0);
        if (nmi)
            machine->master_nmi = false;
        ++cpu->stats.interrupts;
        const uint64_t clocks = context->state.cycles - before_irq;
        cpu->stats.elapsed_clocks += clocks;
        sh7604_bsc_advance(&cpu->bsc, clocks);
    }
    if (context->state.sleeping) {
        uint64_t elapsed = 1;
        if (standby && index == SATURN_MASTER && !machine->slave_running &&
            machine->smpc.completion_clock && !machine->smpc.clock_wakeup &&
            machine->vdp2.raster_deadline > cpu->stats.elapsed_clocks) {
            /* Standby masks ordinary interrupts. Service the display edges
               that govern clock-change wakeup without stepping an idle CPU. */
            elapsed = machine->vdp2.raster_deadline - cpu->stats.elapsed_clocks;
        }
        cpu->stats.elapsed_clocks += elapsed;
        sh7604_bsc_advance(&cpu->bsc, elapsed);
        return SH2_STEP_OK;
    }
#ifdef SATURNLLR_FRT_WAIT_HLE
    if (index == SATURN_SLAVE && park_slave_wait(machine, cpu))
        return SH2_STEP_OK;
#endif
    const uint64_t before = context->state.cycles;
    const uint32_t pc = context->state.pc;
    const SaturnPerfBucket code = index == SATURN_MASTER ? SATURN_PERF_MASTER : SATURN_PERF_SLAVE;
#ifdef SATURNLLR_SH2_INTERPRETER
    saturn_profile_bucket(profile, code);
    bool interpreted;
    const Sh2StepResult result = sh2_step_with_fallback(context, NULL, &interpreted);
    if (result == SH2_STEP_OK && interpreted) {
        ++cpu->stats.interpreted_steps;
        saturn_profile_bucket(profile, SATURN_PERF_EXECUTION_MAP);
        uint32_t physical;
        if (cpu->fetched_pc == pc && external_address(pc, &physical))
            saturn_execution_mark(machine->execution, physical, cpu->fetched_word, machine->low_ram, machine->high_ram);
        if (context->state.delay_pending && cpu->fetched_pc == pc)
            record_control_transfer(machine->execution, pc, cpu->fetched_word, context->state.delay_target);
    }
#else
    saturn_profile_bucket(profile, SATURN_PERF_DISPATCH);
    uint16_t word;
    Sh2StepResult result = sh2_fetch16(context, &word);
    if (result != SH2_STEP_OK)
        return result;

    /* Bind each boot ROM alias to the same catalog while leaving the
       architectural PC intact for branches and PC-relative loads. */
    uint32_t physical;
    if (!external_address(pc, &physical))
        physical = pc;
    const bool in_work_ram = work_ram(machine, physical) != NULL;
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    const uint32_t index_pc = physical < 0x00100000 ? physical & (SATURN_BIOS_SIZE - 1) : physical;
    const Sh2NativeOp execute = saturn_native_dispatch_lookup(machine->native_dispatch, index_pc, word);
#else
    Sh2NativeOp execute = NULL;
    if (rom_address(machine, physical)) {
        execute = sh2_native_lookup(machine->firmware, physical & (SATURN_BIOS_SIZE - 1), word);
    } else if (in_work_ram) {
        for (size_t i = 0; i < machine->copy_count; ++i) {
            const SaturnFirmwareCopy *copy = &machine->copies[i];
            const uint32_t offset = physical - copy->ram_base;
            if (offset < copy->size) {
                execute = sh2_native_lookup(machine->firmware, copy->rom_offset + offset, word);
                if (execute)
                    break;
            }
        }
        for (size_t i = 0; i < machine->ram_catalog_count && !execute; ++i)
            execute = sh2_native_lookup(machine->ram_catalogs[i], physical, word);
    }
#endif
    if (execute) {
        saturn_profile_bucket(profile, SATURN_PERF_EXECUTION_MAP);
        saturn_execution_mark(machine->execution, physical, word, machine->low_ram, machine->high_ram);
        saturn_profile_bucket(profile, code);
        result = execute(context);
        saturn_profile_bucket(profile, SATURN_PERF_EXECUTION_MAP);
        if (result == SH2_STEP_OK) {
            if (context->state.delay_pending)
                record_control_transfer(machine->execution, pc, word, context->state.delay_target);
            ++cpu->stats.native_steps;
            cpu->stats.native_work_ram_steps += in_work_ram;
        }
    } else {
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
        {
            saturn_profile_bucket(profile, SATURN_PERF_EXECUTION_MAP);
            saturn_execution_mark(machine->execution, physical, word, machine->low_ram, machine->high_ram);
            saturn_profile_bucket(profile, code);
            if (machine->miss_sink)
                machine->miss_sink(machine->miss_user, index, machine->frames, physical, word);
#ifdef SATURNLLR_STOP_ON_MISS
            return SH2_STEP_NATIVE_MISS;
#endif
            bool interpreted;
            result = sh2_step_with_fallback(context, NULL, &interpreted);
            saturn_profile_bucket(profile, SATURN_PERF_EXECUTION_MAP);
            if (result == SH2_STEP_OK && interpreted) {
                ++cpu->stats.interpreted_steps;
                if (context->state.delay_pending)
                    record_control_transfer(machine->execution, pc, word, context->state.delay_target);
            }
        }
#else
        {
            return SH2_STEP_NATIVE_MISS;
        }
#endif
    }
#endif
    saturn_profile_bucket(profile, SATURN_PERF_SCHEDULER);
    const uint64_t retired = context->state.cycles - before;
    cpu->stats.elapsed_clocks += retired;
    sh7604_bsc_advance(&cpu->bsc, retired);
    return result;
}
static Sh2StepResult advance_scu_dsp(SaturnMachine *machine, uint64_t clocks, bool observe)
{
    SaturnScuDsp *dsp = &machine->scu.dsp;
    SaturnCpu *master = &machine->cpu[SATURN_MASTER];
    SaturnProfiler *profile = machine->profile;
    const SaturnPerfBucket parent = profile->bucket;
    saturn_profile_bucket(profile, SATURN_PERF_SCU_DSP);
#ifdef SATURNLLR_FUNCTION_CPU
    machine->scu_dsp_status = saturn_scu_dsp_run_events(dsp, &machine->scu.dsp_event, clocks, observe,
                                                       scu_dma_read, scu_dma_write, master);
#else
    (void)observe;
    machine->scu_dsp_status = saturn_scu_dsp_advance(dsp, clocks, scu_dma_read, scu_dma_write, master);
#endif
    saturn_profile_bucket(profile, parent);
    if (dsp->end_irq) {
        dsp->end_irq = false;
        machine->scu.irq_pending |= SCU_IRQ_DSP_END;
    }
    if (machine->scu_dsp_status == SATURN_SCU_DSP_MISS)
        return SH2_STEP_NATIVE_MISS;
    return machine->scu_dsp_status == SATURN_SCU_DSP_OK ? SH2_STEP_OK : SH2_STEP_UNSUPPORTED;
}

static Sh2StepResult advance_board(SaturnMachine *machine, uint64_t clocks, Sh2StepResult result)
{
    SaturnCpu *master = &machine->cpu[SATURN_MASTER], *slave = &machine->cpu[SATURN_SLAVE];
    SaturnProfiler *profile = machine->profile;
    ++profile->live.board_passes;
    saturn_profile_bucket(profile, SATURN_PERF_SMPC);
#ifdef SATURNLLR_FUNCTION_CPU
    const SaturnDigitalPad *pads = machine->latched_pads;
#else
    const SaturnDigitalPad *pads = machine->pads;
#endif
    const SaturnSmpcEvent system_event = saturn_smpc_advance(
        &machine->smpc, pads, machine->sound.running, clocks);
    if (system_event == SATURN_SMPC_INTERRUPT)
        machine->scu.irq_pending |= SCU_IRQ_SMPC;
    if (system_event == SATURN_SMPC_SOUND_START || system_event == SATURN_SMPC_SOUND_STOP)
        saturn_scsp_run_cpu(&machine->sound, system_event == SATURN_SMPC_SOUND_START, clocks);
    if (system_event == SATURN_SMPC_SLAVE_STOP) {
#ifdef SATURNLLR_FRT_WAIT_HLE
        wake_slave_wait(machine, clocks);
#endif
        machine->slave_running = false;
    }
    if (system_event == SATURN_SMPC_NMI) {
        machine->master_nmi = true;
        master->dmac.operation |= 2; /* NMIF. */
        master->dmac.operation_read &= (uint8_t)~2u;
    }
    if (system_event == SATURN_SMPC_CLOCK_320 || system_event == SATURN_SMPC_CLOCK_352) {
        const bool wide = system_event == SATURN_SMPC_CLOCK_352;
        const unsigned hz = wide ? SATURN_NTSC_352_HZ : SATURN_NTSC_320_HZ;
        saturn_profile_bucket(profile, SATURN_PERF_SOUND_CPU);
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, clocks);
        saturn_profile_bucket(profile, SATURN_PERF_SMPC);
        if (sound_result != M68K_STEP_OK)
            return sound_result == M68K_STEP_MISS ? SH2_STEP_NATIVE_MISS : SH2_STEP_UNSUPPORTED;
        saturn_scsp_clock_reset(&machine->sound, hz);
        reset_sprite_video(&machine->vdp1);
        saturn_vdp2_clock_reset(&machine->vdp2, clocks, wide);
        machine->vdp2.profile = profile;
        const SaturnScuDspStats dsp_stats = saturn_machine_scu_dsp_stats(machine);
        saturn_scu_power_on(&machine->scu);
        machine->scu.dsp.catalog = machine->scu_dsp_catalog;
        machine->scu.dsp.native_steps = dsp_stats.native_steps;
        machine->scu.dsp.interpreted_steps = dsp_stats.interpreted_steps;
#ifdef SATURNLLR_FRT_WAIT_HLE
        wake_slave_wait(machine, clocks);
#endif
        machine->slave_running = machine->sound_irq_line = machine->vblank = false;
        saturn_cd_set_clock(&machine->cd, clocks, hz);
    }
    if (system_event == SATURN_SMPC_SLAVE_START && !machine->slave_running) {
        reset_cpu(slave, true, clocks);
        const Sh2StepResult reset = sh2_power_on(&slave->context);
        if (reset != SH2_STEP_OK) {
            machine->last_cpu = SATURN_SLAVE;
            return reset;
        }
        machine->slave_running = true;
    }
#ifdef SATURNLLR_BLOCK_AUDIO
    if (clocks && machine->sound.external_source &&
        ((machine->cd.command_deadline && machine->cd.command_deadline <= clocks) ||
         (machine->cd.drive_deadline && machine->cd.drive_deadline <= clocks))) {
        /* Preserve the PCM that predates changes to the CD audio queue. */
        saturn_profile_bucket(profile, SATURN_PERF_SOUND_CPU);
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, clocks - 1);
        if (sound_result != M68K_STEP_OK)
            return sound_result == M68K_STEP_MISS ? SH2_STEP_NATIVE_MISS : SH2_STEP_UNSUPPORTED;
    }
#endif
    saturn_profile_bucket(profile, SATURN_PERF_CD);
    saturn_cd_advance(&machine->cd, clocks);
    saturn_profile_bucket(profile, SATURN_PERF_VDP2_TIMING);
    const unsigned video_edges = saturn_vdp2_advance(&machine->vdp2, clocks);
    if (video_edges & SATURN_VBLANK_IN) {
        machine->vblank = true;
#ifdef SATURNLLR_FUNCTION_CPU
        memcpy(machine->latched_pads, machine->pads, sizeof(machine->pads));
#endif
        machine->scu.irq_pending |= SCU_IRQ_VBLANK_IN;
        saturn_profile_bucket(profile, SATURN_PERF_SMPC);
        saturn_smpc_vblank_in(&machine->smpc, clocks);
    }
    saturn_profile_bucket(profile, SATURN_PERF_BOARD);
    if (video_edges & SATURN_VBLANK_OUT) {
        machine->vblank = false;
        ++machine->frames;
        machine->scu.irq_pending |= SCU_IRQ_VBLANK_OUT;
    }
    if (video_edges & SATURN_HBLANK_IN)
        machine->scu.irq_pending |= SCU_IRQ_HBLANK_IN;
    if (result == SH2_STEP_OK) {
        unsigned dma_triggers = video_edges | (1u << 7);
        if (video_edges || (machine->scu.timer_deadline && machine->scu.timer_deadline <= clocks)) {
            const SaturnVdp2 *video = &machine->vdp2;
            saturn_profile_bucket(profile, SATURN_PERF_SCU_TIMERS);
            dma_triggers |= saturn_scu_advance_timers(&machine->scu, clocks, video_edges, video->line,
                                                     video->raster_deadline - video->line_blank_clocks);
            saturn_profile_bucket(profile, SATURN_PERF_BOARD);
        }
#ifdef SATURNLLR_GPU_VIDEO
        unsigned native_width;
        machine->vdp1.wide_viewport = saturn_machine_wide_margin(machine, &native_width) != 0;
        machine->vdp1.wide_projected_x = machine->wide_quad_x && machine->vdp1.wide_viewport;
        machine->vdp1.wide_native_width = (int)native_width;
#else
        unsigned native_width;
        machine->vdp1.wide_projected_x = machine->wide_quad_x && saturn_machine_wide_margin(machine, &native_width);
        machine->vdp1.wide_native_width = (machine->vdp2.tvmd & 1) ? 352 : 320;
#endif
        const SaturnVdp1Result draw = saturn_vdp1_advance(&machine->vdp1, clocks,
                                                        (video_edges & SATURN_VBLANK_OUT) != 0);
        if (draw == SATURN_VDP1_DRAW_END) {
            machine->scu.irq_pending |= SCU_IRQ_DRAW_END;
            dma_triggers |= 1u << 6;
        }
        if (draw == SATURN_VDP1_UNSUPPORTED) {
            fprintf(stderr, "VDP1 stopped at command %04x, display mode %04x, frame control %04x\n",
                    (unsigned)machine->vdp1.current_command, (unsigned)machine->vdp1.display_mode,
                    (unsigned)machine->vdp1.frame_control);
            return SH2_STEP_UNSUPPORTED;
        }
        saturn_profile_bucket(profile, SATURN_PERF_SOUND_CPU);
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, clocks);
        saturn_profile_bucket(profile, SATURN_PERF_BOARD);
        const bool sound_irq = saturn_scsp_main_irq(&machine->sound);
        if (sound_irq && !machine->sound_irq_line) {
            machine->scu.irq_pending |= SCU_IRQ_SOUND;
            dma_triggers |= 1u << 5;
        }
        machine->sound_irq_line = sound_irq;
        if ((dma_triggers & machine->scu.dma_start_factors) || machine->scu.dma_deadline) {
            saturn_profile_bucket(profile, SATURN_PERF_SCU_DMA);
#ifdef SATURNLLR_FUNCTION_CPU
            saturn_scu_run_dma(&machine->scu, dma_triggers, scu_dma_read, scu_dma_write, scu_dma_copy, master);
#else
            saturn_scu_advance_dma(&machine->scu, clocks, dma_triggers, scu_dma_read, scu_dma_write, master);
#endif
            saturn_profile_bucket(profile, SATURN_PERF_BOARD);
        }
        SaturnScuDsp *dsp = &machine->scu.dsp;
        if ((dsp->flags & SCU_DSP_EXEC) || dsp->single_step || dsp->dma_count) {
            const Sh2StepResult dsp_result = advance_scu_dsp(machine, clocks, false);
            if (dsp_result != SH2_STEP_OK)
                return dsp_result;
        }
        if (sound_result == M68K_STEP_MISS)
            return SH2_STEP_NATIVE_MISS;
        if (sound_result != M68K_STEP_OK)
            return SH2_STEP_UNSUPPORTED;
    }
    return result;
}

#if defined(SATURNLLR_BOARD_DEADLINES) || defined(SATURNLLR_FUNCTION_CPU)
static void earlier_event(uint64_t *deadline, uint64_t candidate)
{
    if (candidate && candidate < *deadline)
        *deadline = candidate;
}

static uint64_t board_deadline(const SaturnMachine *machine, uint64_t clocks)
{
    const SaturnScu *scu = &machine->scu;
    const SaturnScuDsp *dsp = &scu->dsp;
    if (machine->smpc.clock_reset_pending || (scu->dma_start_factors & 0x80) || dsp->end_irq)
        return clocks;

    const SaturnCdBlock *cd = &machine->cd;
#ifdef SATURNLLR_FUNCTION_CPU
    uint64_t deadline = saturn_scsp_sample_deadline(&machine->sound);
    const bool horizontal = !(scu->irq_mask & SCU_IRQ_HBLANK_IN) ||
                            (scu->dma_start_factors & SATURN_HBLANK_IN) || (scu->timer_mode & 1) ||
                            (machine->slave_running && ((machine->cpu[SATURN_SLAVE].context.state.sr >> 4) & 15) < 2);
    earlier_event(&deadline, saturn_vdp2_event_deadline(&machine->vdp2, horizontal));
    earlier_event(&deadline, saturn_smpc_event_deadline(&machine->smpc));
#else
    uint64_t deadline = saturn_scsp_deadline(&machine->sound);
    earlier_event(&deadline, machine->vdp2.raster_deadline);
    earlier_event(&deadline, machine->smpc.completion_clock);
#endif
    earlier_event(&deadline, cd->command_deadline);
    earlier_event(&deadline, cd->report_deadline);
#ifdef SATURNLLR_FUNCTION_CPU
    earlier_event(&deadline, saturn_cd_drive_event(cd));
#else
    earlier_event(&deadline, cd->drive_deadline);
#endif
    earlier_event(&deadline, cd->auth_deadline);
    earlier_event(&deadline, cd->directory_deadline);
    if (machine->vdp1.drawing)
        earlier_event(&deadline, machine->vdp1.draw_clock);
    earlier_event(&deadline, scu->timer_deadline);
    earlier_event(&deadline, scu->dma_deadline);
#ifdef SATURNLLR_FUNCTION_CPU
    const uint64_t dsp_event = saturn_scu_dsp_next_event(dsp, &scu->dsp_event, clocks);
    if (dsp_event <= clocks)
        return clocks;
    earlier_event(&deadline, dsp_event);
#else
    if (dsp->single_step || ((dsp->flags & SCU_DSP_EXEC) && !dsp->paused)) {
        if (!dsp->deadline)
            return clocks;
        earlier_event(&deadline, dsp->deadline);
    }
    if (dsp->dma_count) {
        if (!dsp->dma_deadline)
            return clocks;
        earlier_event(&deadline, dsp->dma_deadline);
    }
#endif
    return deadline;
}
#endif

static void finish_profile_field(SaturnMachine *machine)
{
    SaturnProfiler *profile = machine->profile;
    for (unsigned i = 0; i < 2; ++i) {
        const SaturnCpuStats *stats = &machine->cpu[i].stats;
        profile->live.sh2_native_instructions[i] = stats->native_steps - profile->last_native_instructions[i];
        profile->live.sh2_interpreted_instructions[i] = stats->interpreted_steps - profile->last_interpreted_instructions[i];
        profile->live.sh2_fallback_episodes[i] = stats->fallback_episodes;
        profile->live.sh2_in_fallback[i] = stats->in_fallback;
        profile->live.sh2_interrupts[i] = stats->interrupts - profile->last_interrupts[i];
        profile->last_native_instructions[i] = stats->native_steps;
        profile->last_interpreted_instructions[i] = stats->interpreted_steps;
        profile->last_interrupts[i] = stats->interrupts;
    }
    const uint64_t sound = machine->sound.cpu_native_steps + machine->sound.cpu_interpreted_steps;
    profile->live.sound_instructions = sound - profile->last_sound_instructions;
    profile->last_sound_instructions = sound;
    profile->live.pad_polls = machine->smpc.pad_polls - profile->last_pad_polls;
    profile->last_pad_polls = machine->smpc.pad_polls;
    saturn_profile_finish_field(profile, machine->frames);
}

#ifdef SATURNLLR_FUNCTION_CPU
static void charge_function(SaturnCpu *cpu)
{
    Sh2FunctionContext *function = &cpu->function;
    cpu->stats.elapsed_clocks += function->pending_cost;
    cpu->stats.native_steps += function->pending_instructions;
    if ((function->pc & 0x07ffffff) >= 0x00200000)
        cpu->stats.native_work_ram_steps += function->pending_instructions;
    function->pending_cost = function->pending_instructions = 0;
}

static void publish_function(const SaturnCpu *cpu, Sh2State *state)
{
    const Sh2FunctionContext *function = &cpu->function;
    memcpy(state->r, function->registers.r, sizeof(state->r));
    state->sr = function->registers.sr;
    state->gbr = function->registers.gbr;
    state->vbr = function->registers.vbr;
    state->pr = function->registers.pr;
    state->mach = function->registers.mach;
    state->macl = function->registers.macl;
    state->pc = function->pc;
    state->cycles = cpu->stats.elapsed_clocks;
    state->sleeping = function->sleeping;
}

static bool bound_function_pc(SaturnCpu *cpu, uint32_t pc)
{
    SaturnMachine *machine = cpu->machine;
    bool mismatch;
    return saturn_function_images_bind(&machine->functions, pc, machine->bios,
                                       machine->low_ram, machine->high_ram, &mismatch) != NULL;
}

static void clear_function_execution(SaturnCpu *cpu)
{
    saturn_function_fiber_destroy(cpu->fiber);
    cpu->fiber = NULL;
    cpu->function = (Sh2FunctionContext){0};
    cpu->result = SH2_STEP_OK;
    cpu->dispatch_resume = false;
    cpu->interpreter_fallback = false;
    cpu->stats.in_fallback = false;
}

static void use_function_fallback(SaturnCpu *cpu, uint32_t pc,
                                  SaturnNativeMissReason reason, uint32_t source)
{
    if (cpu->interpreter_fallback)
        return;
    if (cpu->fiber) {
        charge_function(cpu);
        publish_function(cpu, &cpu->context.state);
    }
    cpu->context.state.pc = pc;
    cpu->context.state.delay_pending = cpu->function.fault_delay_pending;
    cpu->context.state.delay_target = cpu->function.fault_delay_target;
    SaturnCpuStats *stats = &cpu->stats;
    /* All SH2_UNBOUND forms publish registers after the transfer's slot.
       Entry lookup misses also precede their target's first instruction.
       Memory and unimplemented faults must execute their faulting instruction. */
    const bool target_state = cpu->function.has_unbound_target || reason == SATURN_MISS_NO_ENTRY ||
                              reason == SATURN_MISS_MODULE_MISMATCH;
    if (target_state && reason != SATURN_MISS_CODE_WRITE && reason != SATURN_MISS_SOUND_CPU &&
        reason != SATURN_MISS_UNIMPLEMENTED && !cpu->context.state.delay_pending && bound_function_pc(cpu, pc)) {
        clear_function_execution(cpu);
        ++stats->native_rebounds;
        return;
    }
    unsigned row = 0;
    while (row < stats->miss_count && (stats->misses[row].target_pc != pc ||
           stats->misses[row].source_pc != source || stats->misses[row].reason != reason))
        ++row;
    if (row < stats->miss_count)
        ++stats->misses[row].hits;
    else if (row < SATURN_NATIVE_MISS_ROWS) {
        stats->misses[row] = (SaturnNativeMiss){pc, source, reason, cpu->machine->frames, 1};
        ++stats->miss_count;
    } else
        ++stats->miss_overflow;
    ++stats->fallback_episodes;
    stats->in_fallback = true;
    if (stats->fallback_episodes <= 8)
        fprintf(stderr,"native_fallback processor=%s pc=%08x reason=%u field=%llu\n",
            cpu==&cpu->machine->cpu[SATURN_MASTER] ? "master-sh2" : "slave-sh2",
            pc, (unsigned)reason, (unsigned long long)cpu->machine->frames);
    cpu->interpreter_fallback = true;
}

static void unbound_function_miss(SaturnCpu *cpu)
{
    const uint32_t source = cpu->function.pc, target = cpu->function.unbound_target;
    if (cpu->miss_reason == SATURN_MISS_MODULE_MISMATCH && cpu->miss_pc == target)
        return;
    uint16_t word = 0;
    saturn_machine_fetch_word(cpu->machine, source, &word);
    const uint16_t indirect_opcode = word & 0xf0ff;
    const bool indirect = indirect_opcode == 0x402b || indirect_opcode == 0x400b ||
                          indirect_opcode == 0x0023 || indirect_opcode == 0x0003;
    cpu->miss_pc = target;
    cpu->miss_reason = indirect ? SATURN_MISS_UNBOUND_INDIRECT : SATURN_MISS_UNBOUND_BRANCH;
}

static bool function_memory(void *user, uint32_t address, unsigned size, bool write, uint32_t *value)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    charge_function(cpu);
    const uint32_t physical = address & ~0x20000000u;
    if (physical >= 0x05fe0080 && physical <= 0x05fe008c) {
        const uint32_t pending = machine->scu.irq_pending;
        const Sh2StepResult result = advance_scu_dsp(machine, cpu->stats.elapsed_clocks, true);
        if (result != SH2_STEP_OK) {
            cpu->result = result;
            return false;
        }
        if (pending != machine->scu.irq_pending || (machine->scu.dsp.flags & SCU_DSP_END))
            machine->event_pending = true;
    }
    if (physical >= 0x05a00000 && physical < 0x05c00000 && cpu->stats.elapsed_clocks > machine->sound.last_clock) {
        SaturnProfiler *profile = machine->profile;
        const SaturnPerfBucket parent = profile->bucket;
        saturn_profile_bucket(profile, SATURN_PERF_SOUND_CPU);
        const M68kStepResult result = saturn_scsp_advance(&machine->sound, cpu->stats.elapsed_clocks);
        saturn_profile_bucket(profile, parent);
        if (result != M68K_STEP_OK) {
            cpu->miss_pc = cpu->function.pc;
            cpu->miss_reason = SATURN_MISS_SOUND_CPU;
            cpu->result = result == M68K_STEP_MISS ? SH2_STEP_NATIVE_MISS : SH2_STEP_UNSUPPORTED;
            return false;
        }
        machine->event_pending = true;
    }
    if (!write) {
        const bool ok = read(cpu, address, size, false, false, value) == SH2_BUS_OK;
        if (ok && machine->function_write_fault) {
            cpu->miss_reason = SATURN_MISS_CODE_WRITE;
            cpu->result = SH2_STEP_NATIVE_MISS;
            cpu->function.exit_after_instruction = true;
        }
        return ok;
    }
    uint32_t ram_address;
    uint8_t *bytes = external_address(address, &ram_address) ? work_ram(machine, ram_address) : NULL;
    if (bytes) {
        const unsigned bank = ram_address >= 0x06000000;
        const uint32_t offset = physical & (WORK_RAM_SIZE - 1);
        for (unsigned i = 0; i < size; ++i) {
            if (bytes[i] != (uint8_t)(*value >> (8 * (size - i - 1))) &&
                saturn_function_code_word(&machine->functions, bank, offset + i)) {
                /* Defer the whole store. Generated fault publication leaves
                   register write-back and this instruction's retirement undone. */
                machine->function_write_fault |= saturn_function_images_invalidate(
                    &machine->functions, bank, offset, size);
                cpu->miss_reason = SATURN_MISS_CODE_WRITE;
                cpu->result = SH2_STEP_NATIVE_MISS;
                return false;
            }
        }
    }
    if (write_data(cpu, address, size, *value) != SH2_BUS_OK)
        return false;
    if (physical >= 0x05fe0000 && physical < 0x05fe0060 && (machine->scu.dma_start_factors & 0x80)) {
        /* A manual-start write publishes this descriptor. A following guest
           write can reuse the same channel before the next CPU safepoint. */
        SaturnProfiler *profile = machine->profile;
        const SaturnPerfBucket parent = profile->bucket;
        saturn_profile_bucket(profile, SATURN_PERF_SCU_DMA);
        saturn_scu_run_dma(&machine->scu, 1u << 7, scu_dma_read, scu_dma_write, scu_dma_copy,
                           &machine->cpu[SATURN_MASTER]);
        saturn_profile_bucket(profile, parent);
    }
    if (machine->function_write_fault) {
        cpu->miss_reason = SATURN_MISS_CODE_WRITE;
        cpu->result = SH2_STEP_NATIVE_MISS;
        cpu->function.exit_after_instruction = true;
    }
    return true;
}

static Sh2Function resolve_function(void *user, uint32_t pc)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    bool mismatch;
    Sh2Function entry = saturn_function_images_bind(&machine->functions, pc, machine->bios,
                                                   machine->low_ram, machine->high_ram, &mismatch);
    cpu->miss_pc = pc;
    cpu->miss_reason = mismatch ? SATURN_MISS_MODULE_MISMATCH : SATURN_MISS_NO_ENTRY;
    return entry;
}

static void retire_function_loader(void *user, const Sh2FunctionCode *image, uint32_t source, uint32_t destination)
{
    SaturnCpu *cpu = user;
    saturn_function_images_tail(&cpu->machine->functions, image, source, destination);
}

static bool restart_function_loader(void *user, const Sh2FunctionCode *image, uint32_t source, uint32_t destination)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    if (cpu != &machine->cpu[SATURN_MASTER])
        return false;
    const Sh2FunctionContext *slave = machine->slave_running ? &machine->cpu[SATURN_SLAVE].function : NULL;
    return saturn_function_images_restart(&machine->functions, image, source, destination, slave);
}

static bool function_access(SaturnCpu *cpu, uint32_t address, bool write, uint32_t *value)
{
    if (address & 3) {
        fault(cpu, address, 4, write ? *value : 0, write, false);
        return false;
    }
    const bool mapped = write ? sh2_function_mapped_write(&cpu->function, address, 4, *value) :
                                sh2_function_mapped_read(&cpu->function, address, 4, value);
    if (mapped)
        return true;
    return write ? write_data(cpu, address, 4, *value) == SH2_BUS_OK :
                   function_memory(cpu, address, 4, false, value);
}

static Sh2StepResult function_interrupt(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    Sh2FunctionContext *function = &cpu->function;
    Sh2FunctionRegisters *regs = &function->registers;
    uint8_t external_vector = 0;
    const bool master = cpu == &machine->cpu[SATURN_MASTER];
    unsigned priority = master ? saturn_scu_interrupt(&machine->scu, &external_vector) :
                                 machine->vblank ? 6 : machine->vdp2.hblank ? 2 : 0;
    if (!master)
        external_vector = machine->vblank ? 0x43 : 0x41;
    unsigned vector = cpu->system.interrupt_control & 1 ? external_vector : 0x40 + priority / 2;
    bool internal = false;
    const unsigned frt_priority = (cpu->system.interrupt_priority_b >> 8) & 15;
    const unsigned frt = frt_priority > priority ? sh7604_frt_interrupt_flags(&cpu->frt, cpu->stats.elapsed_clocks) : 0;
    if (frt) {
        priority = frt_priority;
        vector = frt & 0x80 ? cpu->system.interrupt_vectors[2] >> 8 : frt & 0x0c ?
                 cpu->system.interrupt_vectors[2] & 127 : cpu->system.interrupt_vectors[3] >> 8;
        internal = true;
    }
    const bool nmi = master && machine->master_nmi;
    const bool standby = function->sleeping && (cpu->system.standby_control & 0x80);
    if (!nmi && (standby || priority <= ((regs->sr >> 4) & 15)))
        return SH2_STEP_OK;
    if (nmi) {
        priority = 15;
        vector = 11;
        machine->master_nmi = false;
    } else if (master && !internal) {
        saturn_scu_ack_interrupt(&machine->scu, external_vector);
    }

    const uint32_t resume = function->pc;
    uint32_t sr = regs->sr, pc = resume, handler_pc;
    if (!function_access(cpu, regs->r[15] - 4, true, &sr) ||
        !function_access(cpu, regs->r[15] - 8, true, &pc) ||
        !function_access(cpu, regs->vbr + 4 * vector, false, &handler_pc))
        return SH2_STEP_BUS_FAULT;
    regs->r[15] -= 8;
    regs->sr = (regs->sr & ~0xf0u) | (priority << 4);
    function->sleeping = false;
    ++cpu->stats.interrupts;
    function->pc = handler_pc;
    if (machine->function_write_fault) {
        function->fault_delay_pending = false;
        function->exit_after_instruction = false;
        cpu->miss_reason = SATURN_MISS_CODE_WRITE;
        cpu->miss_pc = handler_pc;
        return SH2_STEP_NATIVE_MISS;
    }
    const Sh2Function handler = resolve_function(cpu, handler_pc);
    if (!handler) {
        machine->fault = (SaturnBusFault){.address = handler_pc, .instruction = true};
        return SH2_STEP_NATIVE_MISS;
    }
    const Sh2FunctionResult result = sh2_function_finish_tails(function, handler(function));
    if (cpu->result != SH2_STEP_OK)
        return cpu->result;
    if (function->has_unbound_target) {
        unbound_function_miss(cpu);
        machine->fault = (SaturnBusFault){.address = function->unbound_target, .instruction = true};
        return SH2_STEP_NATIVE_MISS;
    }
    if (result == SH2_FUNCTION_UNIMPLEMENTED) {
        cpu->miss_reason = SATURN_MISS_UNIMPLEMENTED;
        cpu->miss_pc = function->pc;
        return SH2_STEP_NATIVE_MISS;
    }
    if (result == SH2_FUNCTION_FAULT)
        return SH2_STEP_BUS_FAULT;
    if (result == SH2_FUNCTION_RESTART || (result == SH2_FUNCTION_RETURNED && function->pc != resume))
        cpu->dispatch_resume = true;
    if (cpu->dispatch_resume || result == SH2_FUNCTION_RETURNED)
        return SH2_STEP_OK;
    fprintf(stderr, "Native SH-2 interrupt vector %02x at %08x exited with status %u\n",
            vector, (unsigned)handler_pc, (unsigned)result);
    return SH2_STEP_UNSUPPORTED;
}

static bool function_service(Sh2FunctionContext *function)
{
    SaturnCpu *cpu = function->user;
    charge_function(cpu);
    publish_function(cpu, &cpu->context.state);
    do {
        saturn_function_fiber_yield(cpu->fiber);
        cpu->result = function_interrupt(cpu);
    } while (function->sleeping && cpu->result == SH2_STEP_OK && !cpu->dispatch_resume);
    return cpu->result == SH2_STEP_OK && !cpu->dispatch_resume;
}

static bool function_idle_poll(Sh2FunctionContext *function, uint32_t address, unsigned size, uint32_t mask,
                               bool wait_while_zero)
{
    SaturnCpu *cpu = function->user;
    SaturnMachine *machine = cpu->machine;
    uint32_t value, physical;
    if (address == SH7604_FRT_BASE + 1 && size == 1 && mask == 0x80) {
        value = cpu->frt.status;
    } else if (!external_address(address, &physical) || (address & (size - 1))) {
        return false;
    } else if ((physical - 0x00200000 < 0x00200000) || physical >= 0x06000000) {
        value = saturn_read_be(work_ram(machine, physical), size);
    } else if (physical - 0x00100000 < 0x00080000 && (physical & 0x7f) == 0x63 && size == 1) {
        value = machine->smpc.busy;
    } else if (physical == 0x05f80004 && size == 2 && mask == 0x08) {
        const uint64_t clocks = cpu->stats.elapsed_clocks + function->pending_cost;
        if (!saturn_vdp2_read_at(&machine->vdp2, physical, size, clocks, &value))
            return false;
    } else {
        return false;
    }
    return ((value & mask) == 0) == wait_while_zero;
}

bool saturn_function_linear_copy(Sh2FunctionContext *function, Sh2FunctionResult *result)
{
    SaturnCpu *cpu = function->user;
    SaturnMachine *machine = cpu->machine;
    Sh2FunctionRegisters *regs = &function->registers;
    const uint32_t dest_address = regs->r[4], source_address = regs->r[5];
    const uint32_t destination = dest_address & ~0x20000000u;
    const uint32_t source = source_address & ~0x20000000u;
    const unsigned bytes = regs->r[6];
    const uint8_t *from = work_ram(machine, source);
    if (!bytes || !from || bytes > WORK_RAM_SIZE - (source & (WORK_RAM_SIZE - 1)))
        return false;
    uint8_t *to = ram_copy_destination(machine, source, destination, bytes);
    if (!to)
        return false;

    const uint64_t cost = (uint64_t)bytes * 6 + 5;
    function->pending_cost += cost;
    function->pending_instructions += (uint64_t)bytes * 5 + 5;
    function->fuel = cost >= function->fuel ? 0 : function->fuel - cost;
    if (!function->fuel) {
        /* Deliver due board reads against the preceding complete RAM buffer.
           The lifted copy publishes its new contents together on return. */
        if (!function_service(function)) {
            *result = SH2_FUNCTION_EXIT;
            return true;
        }
        if (regs->r[4] != dest_address || regs->r[5] != source_address || regs->r[6] != bytes) {
            *result = SH2_FUNCTION_RESTART;
            return true;
        }
        to = ram_copy_destination(machine, source, destination, bytes);
        if (!to) {
            *result = SH2_FUNCTION_FAULT;
            return true;
        }
    }

    const uint32_t last = from[bytes - 1];
    memcpy(to, from, bytes);
    regs->r[0] = regs->r[5] + bytes;
    regs->r[1] = regs->r[4] + bytes;
    regs->r[2] = 0;
    regs->r[3] = last < 128 ? last : last | UINT32_C(0xffffff00);
    regs->sr |= 1;
    function->pc = regs->pr;
    *result = SH2_FUNCTION_RETURNED;
    return true;
}

static void run_function_cpu(void *user)
{
    SaturnCpu *cpu = user;
    Sh2FunctionContext *function = &cpu->function;
    for (;;) {
        const Sh2Function entry = resolve_function(cpu, function->pc);
        if (!entry) {
            cpu->machine->fault = (SaturnBusFault){.address = function->pc, .instruction = true};
            cpu->result = SH2_STEP_NATIVE_MISS;
            break;
        }
        const Sh2FunctionResult result = sh2_function_finish_tails(function, entry(function));
        charge_function(cpu);
        if (cpu->dispatch_resume || result == SH2_FUNCTION_RETURNED || result == SH2_FUNCTION_RESTART) {
            cpu->dispatch_resume = false;
            continue;
        }
        if (cpu->miss_reason == SATURN_MISS_CODE_WRITE && cpu->result == SH2_STEP_NATIVE_MISS)
            cpu->miss_pc = function->pc;
        if (function->has_unbound_target) {
            unbound_function_miss(cpu);
            cpu->machine->fault = (SaturnBusFault){.address = function->unbound_target, .instruction = true};
            cpu->result = SH2_STEP_NATIVE_MISS;
        } else if (cpu->result == SH2_STEP_OK) {
            cpu->miss_pc = function->pc;
            cpu->miss_reason = SATURN_MISS_UNIMPLEMENTED;
            cpu->result = result == SH2_FUNCTION_FAULT ? SH2_STEP_BUS_FAULT :
                          result == SH2_FUNCTION_UNIMPLEMENTED ? SH2_STEP_NATIVE_MISS : SH2_STEP_UNSUPPORTED;
            if (cpu->result == SH2_STEP_UNSUPPORTED)
                fprintf(stderr, "Native SH-2 function at %08x exited with status %u\n",
                        (unsigned)function->pc, (unsigned)result);
        }
        break;
    }
    publish_function(cpu, &cpu->context.state);
}

static bool start_function_cpu(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    const Sh2State *state = &cpu->context.state;
    Sh2FunctionContext *function = &cpu->function;
    function->pc = state->pc;
    memcpy(function->registers.r, state->r, sizeof(state->r));
    function->registers.sr = state->sr;
    function->registers.gbr = state->gbr;
    function->registers.vbr = state->vbr;
    function->registers.pr = state->pr;
    function->registers.mach = state->mach;
    function->registers.macl = state->macl;
    function->sleeping = state->sleeping;
    function->service = function_service;
    function->memory = function_memory;
    function->resolve = resolve_function;
    function->tail_transfer = retire_function_loader;
    function->restart_transfer = restart_function_loader;
    function->user = cpu;
    function->idle_poll = function_idle_poll;
    function->mapped[0] = (Sh2FunctionMemory){0x20000000, 0x06000000, 0x02000000, WORK_RAM_SIZE - 1,
        machine->high_ram, machine->high_ram, machine->functions.wram[1]};
    function->mapped[1] = (Sh2FunctionMemory){0x20000000, 0x00200000, 0x00200000, WORK_RAM_SIZE - 1,
        machine->low_ram, machine->low_ram, machine->functions.wram[0]};
    function->mapped[2] = (Sh2FunctionMemory){0x20000000, 0, 0x00100000, SATURN_BIOS_SIZE - 1, machine->bios, NULL, NULL};
    cpu->fiber = saturn_function_fiber_create(run_function_cpu, cpu);
    return cpu->fiber != NULL;
}

static Sh2StepResult step_function_machine(SaturnMachine *machine)
{
    SaturnProfiler *profile = machine->profile;
    if (++profile->live.turns == 1)
        profile->field_start = saturn_perf_now();
    if (!--profile->next_sample)
        saturn_profile_begin_sample(profile);
    const uint64_t field = machine->frames;
    SaturnCpu *master = &machine->cpu[SATURN_MASTER], *slave = &machine->cpu[SATURN_SLAVE];
    unsigned index = machine->slave_running && slave->stats.elapsed_clocks < master->stats.elapsed_clocks ?
                     SATURN_SLAVE : SATURN_MASTER;
    SaturnCpu *cpu = &machine->cpu[index];
    const uint64_t now = cpu->stats.elapsed_clocks;
    const uint64_t deadline = board_deadline(machine, machine->event_clock);
    Sh2StepResult result = SH2_STEP_OK;
    bool serviced = false;
    if (machine->event_pending || now >= deadline) {
        serviced = true;
        machine->event_pending = false;
        machine->event_clock = now;
        result = advance_board(machine, now, result);
    }
    if (result == SH2_STEP_OK && field == machine->frames) {
        index = machine->slave_running && slave->stats.elapsed_clocks < master->stats.elapsed_clocks ?
                SATURN_SLAVE : SATURN_MASTER;
        cpu = &machine->cpu[index];
        machine->last_cpu = index;
        const uint64_t next_event = board_deadline(machine, machine->event_clock);
        uint64_t fuel = next_event > cpu->stats.elapsed_clocks ? next_event - cpu->stats.elapsed_clocks : 1;
        if (machine->slave_running && fuel > 256)
            fuel = 256;
        cpu->function.fuel = fuel;
        saturn_profile_bucket(profile, index == SATURN_MASTER ? SATURN_PERF_MASTER : SATURN_PERF_SLAVE);
        if (machine->function_write_fault) {
            if (master->fiber)
                use_function_fallback(master, master->function.pc, SATURN_MISS_CODE_WRITE, master->function.pc);
            if (slave->fiber)
                use_function_fallback(slave, slave->function.pc, SATURN_MISS_CODE_WRITE, slave->function.pc);
            machine->function_write_fault = false;
        }
        if (cpu->interpreter_fallback) {
            const uint32_t before = cpu->context.state.pc;
            result = step_cpu(machine, index);
            const Sh2State *state = &cpu->context.state;
            /* RTE is self-contained, so a handler may bind during an episode.
               A partial interrupt entry or delayed branch must finish first. */
            if (result == SH2_STEP_OK && state->pc != before + 2 && !state->delay_pending && !state->sleeping && !state->irq_inhibit &&
                !cpu->context.interrupt_stage && bound_function_pc(cpu, state->pc))
                clear_function_execution(cpu);
        }
        else if (cpu->function.sleeping && !serviced)
            cpu->stats.elapsed_clocks += fuel;
        else if ((!cpu->fiber && !start_function_cpu(cpu)) || !saturn_function_fiber_resume(cpu->fiber))
            result = SH2_STEP_UNSUPPORTED;
        else
            result = cpu->result;
#ifndef SATURNLLR_STOP_ON_MISS
        if (result == SH2_STEP_NATIVE_MISS) {
            use_function_fallback(cpu, cpu->miss_pc, cpu->miss_reason, cpu->function.pc);
            result = SH2_STEP_OK;
        }
#endif
    }
    saturn_profile_end_sample(profile);
    if (field != machine->frames)
        finish_profile_field(machine);
    return result;
}

Sh2StepResult saturn_machine_step(SaturnMachine *machine)
{
    bool attached;
    if (!saturn_function_scheduler_enter(&attached))
        return SH2_STEP_UNSUPPORTED;
    const Sh2StepResult result = step_function_machine(machine);
    saturn_function_scheduler_leave(attached);
    return result;
}
#else
Sh2StepResult saturn_machine_step(SaturnMachine *machine)
{
    SaturnProfiler *profile = machine->profile;
    if (++profile->live.turns == 1)
        profile->field_start = saturn_perf_now();
    if (!--profile->next_sample)
        saturn_profile_begin_sample(profile);
    SaturnCpu *master = &machine->cpu[SATURN_MASTER], *slave = &machine->cpu[SATURN_SLAVE];
    const unsigned index = slave_scheduled(machine) && slave->stats.elapsed_clocks < master->stats.elapsed_clocks ?
                           SATURN_SLAVE : SATURN_MASTER;
    machine->last_cpu = index;
    Sh2StepResult result = step_cpu(machine, index);
    const uint64_t clocks = slave_scheduled(machine) && slave->stats.elapsed_clocks < master->stats.elapsed_clocks ?
                            slave->stats.elapsed_clocks : master->stats.elapsed_clocks;
#ifdef SATURNLLR_BOARD_DEADLINES
    if (result == SH2_STEP_OK && clocks < machine->board_deadline) {
        /* EXTEN can latch the beam position between raster edges. */
        machine->vdp2.scan_clock = clocks;
        saturn_profile_end_sample(profile);
        return result;
    }
    machine->board_deadline = UINT64_MAX;
#endif
    const uint64_t field = machine->frames;
    result = advance_board(machine, clocks, result);
    saturn_profile_bucket(profile, SATURN_PERF_BOARD);
#ifdef SATURNLLR_BOARD_DEADLINES
    refresh_master_irq(machine);
    /* DMA near the end of this pass can write a device whose turn has
       already passed. Its invalidation requests another pass. */
    if (result == SH2_STEP_OK && machine->board_deadline)
        machine->board_deadline = board_deadline(machine, clocks);
    else if (result != SH2_STEP_OK)
        machine->board_deadline = 0;
#endif
    saturn_profile_end_sample(profile);
    if (machine->frames != field)
        finish_profile_field(machine);
    return result;
}
#endif

Sh2StepResult saturn_machine_run_frame(SaturnMachine *machine)
{
    const uint64_t current = machine->frames;
    Sh2StepResult result;
#ifdef SATURNLLR_FUNCTION_CPU
    bool attached;
    if (!saturn_function_scheduler_enter(&attached))
        return SH2_STEP_UNSUPPORTED;
    do {
        result = step_function_machine(machine);
    } while (result == SH2_STEP_OK && current == machine->frames);
    saturn_function_scheduler_leave(attached);
#else
    do {
        result = saturn_machine_step(machine);
    } while (result == SH2_STEP_OK && current == machine->frames);
#endif
    return result;
}

uint64_t saturn_machine_frame_count(const SaturnMachine *machine)
{
    return machine->frames;
}

bool saturn_machine_perf_read(const SaturnMachine *machine, uint64_t field, SaturnPerfFrame *out)
{
    const SaturnPerfFrame *row = &machine->profile->history[field % SATURN_PERF_HISTORY];
    if (!field || row->field != field)
        return false;
    *out = *row;
    return true;
}

double saturn_machine_perf_boundary_ticks(const SaturnMachine *machine)
{
    return machine->profile->boundary_ticks;
}

void saturn_machine_perf_wall(const SaturnMachine *machine, uint64_t begin, uint64_t end)
{
    if (machine->frames) {
        SaturnPerfFrame *row = &machine->profile->history[machine->frames % SATURN_PERF_HISTORY];
        row->begin_tick = begin;
        row->end_tick = end;
        row->wall_ticks = end - begin;
    }
}

void saturn_machine_perf_frontend(const SaturnMachine *machine, SaturnPerfBucket bucket, uint64_t ticks)
{
    if (machine->frames && bucket >= SATURN_PERF_COMPOSE && bucket < SATURN_PERF_BUCKETS)
        machine->profile->history[machine->frames % SATURN_PERF_HISTORY].ticks[bucket] += ticks;
}

bool saturn_machine_write_execution_map(const SaturnMachine *machine, FILE *output)
{
    return saturn_execution_write(machine->execution, output);
}

bool saturn_machine_capture_code_image(SaturnMachine *machine, uint32_t entry, uint32_t base,
                                      size_t size, uint8_t *bytes, bool *captured)
{
#if SATURNLLR_DEBUG_RINGS
    const bool low=base>=0x00200000 && base<0x00300000;
    const bool high=base>=0x06000000 && base<0x06100000;
    if (!machine || !bytes || !captured || !size || (!low && !high) ||
        size>WORK_RAM_SIZE-(base & (WORK_RAM_SIZE-1)) ||
        entry<base || entry-base>=size || (entry & 1) || machine->execution->image_count==16)
        return false;
    SaturnExecutionMap *map=machine->execution;
    const unsigned i=map->image_count++;
    map->images[i].entry=entry;map->images[i].base=base;map->images[i].size=size;
    map->images[i].bytes=bytes;map->images[i].captured=captured;
    *captured=false;
    return true;
#else
    (void)machine;(void)entry;(void)base;(void)size;(void)bytes;(void)captured;
    return false;
#endif
}

unsigned saturn_machine_last_cpu(const SaturnMachine *machine)
{
    return machine->last_cpu;
}

SaturnScuDspStats saturn_machine_scu_dsp_stats(const SaturnMachine *machine)
{
    const SaturnScuDsp *dsp = &machine->scu.dsp;
    return (SaturnScuDspStats){
        .native_steps = dsp->native_steps, .interpreted_steps = dsp->interpreted_steps,
        .pc = dsp->executed_pc, .word = dsp->program[dsp->executed_pc], .status = machine->scu_dsp_status
    };
}

const Sh2State *saturn_machine_cpu_state(const SaturnMachine *machine, unsigned cpu)
{
    return &machine->cpu[cpu].context.state;
}

SaturnCpuStats saturn_machine_cpu_stats(const SaturnMachine *machine, unsigned cpu)
{
    SaturnCpuStats stats = machine->cpu[cpu].stats;
#ifdef SATURNLLR_FRT_WAIT_HLE
    const uint64_t now = machine->cpu[SATURN_MASTER].stats.elapsed_clocks;
    if (cpu == SATURN_SLAVE && machine->slave_frt_wait && now > stats.elapsed_clocks) {
        const FrtPollProgress progress = frt_poll_progress(now - stats.elapsed_clocks);
        stats.elapsed_clocks += 6 * progress.rounds + progress.part;
        stats.hle_wait_steps += 4 * progress.rounds + progress.part;
    }
#endif
    return stats;
}

const SaturnBusFault *saturn_machine_bus_fault(const SaturnMachine *machine)
{
    return &machine->fault;
}

uint64_t saturn_machine_sound_dsp_word(const SaturnMachine *machine, unsigned step)
{
    if (step >= SATURN_SCSP_DSP_PROGRAM_STEPS)
        return 0;
    return saturn_scsp_dsp_opcode(&machine->sound, step);
}

bool saturn_machine_sound_dsp_miss(const SaturnMachine *machine, unsigned *step)
{
    if (!machine->sound.dsp_miss)
        return false;
    *step = machine->sound.dsp_miss - 1;
    return true;
}

void saturn_machine_cd_registers(const SaturnMachine *machine, uint16_t command[4], uint16_t response[4],
                                 uint16_t *irq, uint16_t *mask)
{
    const SaturnCdBlock *cd = &machine->cd;
    memcpy(command, cd->command, sizeof(cd->command));
    memcpy(response, cd->response, sizeof(cd->response));
    *irq = cd->interrupt;
    *mask = cd->mask;
}

void saturn_machine_scu_dsp_program(const SaturnMachine *machine, uint8_t program[4 * SATURN_SCU_DSP_PROGRAM_STEPS])
{
    for (unsigned i = 0; i < SATURN_SCU_DSP_PROGRAM_STEPS; ++i)
        saturn_write_be(program + 4 * i, 4, machine->scu.dsp.program[i]);
}

bool saturn_machine_fetch_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word)
{
    uint32_t physical;
    if ((pc & 1) || !external_address(pc, &physical))
        return false;
    const uint8_t *bytes = rom_address(machine, physical);
    if (physical >= 0x06000000 && physical < 0x08000000)
        bytes = machine->high_ram + (physical & (WORK_RAM_SIZE - 1));
    else if (physical >= 0x00200000 && physical < 0x00400000)
        bytes = machine->low_ram + (physical & (WORK_RAM_SIZE - 1));
    if (!bytes)
        return false;
    *word = (uint16_t)saturn_read_be(bytes, 2);
    return true;
}

bool saturn_machine_load_battery(SaturnMachine *machine, const SaturnBattery *battery)
{
    if (machine->cpu[SATURN_MASTER].stats.elapsed_clocks != 0 ||
        !saturn_smpc_load_battery(&machine->smpc, battery->rtc, battery->rtc_set, battery->settings))
        return false;
    memcpy(machine->backup, battery->backup_ram, sizeof(machine->backup));
#ifdef SATURNLLR_DIRECT_BOOT
    machine->backup_initialized = true;
#endif
    return true;
}

void saturn_machine_get_battery(SaturnMachine *machine, SaturnBattery *battery)
{
    const uint64_t master = machine->cpu[SATURN_MASTER].stats.elapsed_clocks;
    const uint64_t slave = machine->cpu[SATURN_SLAVE].stats.elapsed_clocks;
    const uint64_t clocks = slave_scheduled(machine) && slave < master ? slave : master;
    memcpy(battery->backup_ram, machine->backup, sizeof(machine->backup));
    battery->rtc_set = saturn_smpc_get_battery(&machine->smpc, clocks, battery->rtc, battery->settings);
}

const M68kStepState *saturn_machine_sound_state(const SaturnMachine *machine)
{
    return &machine->sound.cpu.state;
}

M68kStepResult saturn_machine_sound_status(const SaturnMachine *machine)
{
    return machine->sound.result;
}

void saturn_machine_sound_cpu_coverage(const SaturnMachine *machine, uint64_t *native, uint64_t *interpreted)
{
    *native = machine->sound.cpu_native_steps;
    *interpreted = machine->sound.cpu_interpreted_steps;
}

void saturn_machine_sound_dsp_coverage(const SaturnMachine *machine, uint64_t *native, uint64_t *interpreted)
{
    *native = machine->sound.dsp_native_steps;
    *interpreted = machine->sound.dsp_interpreted_steps;
}

uint64_t saturn_machine_audio_samples(const SaturnMachine *machine, uint64_t *audible)
{
    *audible = machine->sound.audible_samples;
    return machine->sound.samples;
}

bool saturn_machine_sound_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word)
{
    return saturn_scsp_fetch(&machine->sound, pc, word);
}

const M68kStepEntry *saturn_machine_sound_binding(const SaturnMachine *machine, uint32_t pc)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    return saturn_scsp_bound_entry(&machine->sound, pc);
#else
    (void)machine;
    (void)pc;
    return NULL;
#endif
}

const M68kStepEntry *const *saturn_machine_sound_code(const SaturnMachine *machine)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    return machine->sound.bound_code;
#else
    (void)machine;
    return NULL;
#endif
}

const uint8_t *saturn_machine_sound_ram(const SaturnMachine *machine, size_t *bytes)
{
    *bytes = sizeof(machine->sound.ram);
    return machine->sound.ram;
}

bool saturn_machine_peek_sound_slot(const SaturnMachine *machine, unsigned slot, unsigned word,
                                    uint16_t *value)
{
    if (slot >= 32 || word >= 12)
        return false;
    *value = machine->sound.slots[slot][word];
    return true;
}

const uint8_t *saturn_machine_high_ram(const SaturnMachine *machine, size_t *bytes)
{
    *bytes = sizeof(machine->high_ram);
    return machine->high_ram;
}

const uint8_t *saturn_machine_low_ram(const SaturnMachine *machine, size_t *bytes)
{
    *bytes = sizeof(machine->low_ram);
    return machine->low_ram;
}

const uint8_t *saturn_machine_vdp1_ram(const SaturnMachine *machine, size_t *bytes,
                                      uint32_t *command_offset)
{
    *bytes = sizeof(machine->vdp1.vram);
    *command_offset = (uint32_t)machine->vdp1.current_command * 8;
    return machine->vdp1.vram;
}

const uint8_t *saturn_machine_vdp1_framebuffers(const SaturnMachine *machine, size_t *bytes,
                                                unsigned *draw_buffer)
{
    *draw_buffer = machine->vdp1.draw_buffer;
#ifdef SATURNLLR_GPU_VIDEO
    const uint8_t *pixels = machine->vdp1.gpu ? machine->vdp1.gpu->framebuffers(machine->vdp1.gpu_user) : NULL;
    *bytes = pixels ? 2 * SATURN_VDP1_FRAME_SIZE : 0;
    return pixels;
#else
    *bytes = sizeof(machine->vdp1.framebuffer);
    return (const uint8_t *)&machine->vdp1.framebuffer;
#endif
}

#ifdef SATURNLLR_GPU_VIDEO
void saturn_machine_set_gpu_video(SaturnMachine *machine, const SaturnGpuVideoOps *ops, void *user)
{
    machine->vdp1.gpu = ops;
    machine->vdp1.gpu_user = user;
}

SaturnVdp2 *saturn_machine_gpu_backgrounds(const SaturnMachine *machine, unsigned *buffer)
{
    *buffer = machine->vdp1.draw_buffer ^ 1;
    /* Rendering updates upload bookkeeping only. */
    return (SaturnVdp2 *)&machine->vdp2;
}
#endif

const uint8_t *saturn_machine_vdp2_vram(const SaturnMachine *machine, size_t *bytes)
{
    *bytes = sizeof(machine->vdp2.vram);
    return machine->vdp2.vram;
}

const uint8_t *saturn_machine_vdp2_cram(const SaturnMachine *machine, size_t *bytes)
{
    *bytes = sizeof(machine->vdp2.cram);
    return machine->vdp2.cram;
}

bool saturn_machine_peek_vdp2_register(const SaturnMachine *machine, unsigned offset, uint16_t *value)
{
    const SaturnVdp2 *video = &machine->vdp2;
    if ((offset & 1) || offset >= sizeof(video->registers))
        return false;
    switch (offset) {
    case 0: *value = video->tvmd; return true;
    case 2: *value = video->external_enable; return true;
    case 0x0e: *value = video->ram_control; return true;
    default: *value = video->registers[offset / 2]; return true;
    }
}

bool saturn_machine_render_frame(const SaturnMachine *machine, uint8_t *rgb, size_t capacity,
                                  unsigned *width, unsigned *height)
{
#ifdef SATURNLLR_GPU_VIDEO
    return saturn_machine_render_wide_frame(machine, 0, 0, rgb, capacity, width, height);
#else
    const SaturnVdp1 *sprites = &machine->vdp1;
    const uint64_t start = saturn_perf_now();
    const bool ok = saturn_vdp2_render(&machine->vdp2, sprites->framebuffer[sprites->draw_buffer ^ 1],
                                       rgb, capacity, width, height);
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    return ok;
#endif
}

bool saturn_machine_enable_wide_video(SaturnMachine *machine)
{
#ifdef SATURNLLR_GPU_VIDEO
    (void)machine;
    return true;
#else
    if (!machine->vdp1.wide_frames)
        machine->vdp1.wide_frames = calloc(2, SATURN_VDP1_WIDE_FRAME_SIZE);
    return machine->vdp1.wide_frames != NULL;
#endif
}

void saturn_machine_enable_wide_quad_x(SaturnMachine *machine)
{
    machine->wide_quad_x = true;
}

static unsigned fitted_margin(unsigned native, unsigned width, unsigned height)
{
    if (!height)
        return 0;
    const uint64_t fitted = (uint64_t)native * width * 3 / (UINT64_C(4) * height);
    if (fitted <= native)
        return 0;
    const uint64_t extra = (fitted - native) / 2;
    return extra < SATURN_WIDE_MAX_MARGIN ? (unsigned)extra : SATURN_WIDE_MAX_MARGIN;
}

void saturn_machine_set_video_target(SaturnMachine *machine, unsigned width, unsigned height)
{
    if (width == machine->video_target_width && height == machine->video_target_height)
        return;
    machine->video_target_width = width;
    machine->video_target_height = height;
    machine->video_margin_320 = fitted_margin(320, width, height);
    machine->video_margin_352 = fitted_margin(352, width, height);
#ifndef SATURNLLR_GPU_VIDEO
    machine->vdp1.wide_timing = machine->video_margin_320 || machine->video_margin_352;
#endif
}

unsigned saturn_machine_wide_margin(const SaturnMachine *machine, unsigned *native_width)
{
    const bool wide_clock = (machine->vdp2.tvmd & 1) != 0;
    *native_width = wide_clock ? 352 : 320;
    if (!(machine->vdp2.registers[0x020 / 2] & 0x10))
        return 0;
    return wide_clock ? machine->video_margin_352 : machine->video_margin_320;
}

void saturn_machine_set_wide_hud(SaturnMachine *machine, const SaturnWideHudLayout *layout)
{
    machine->vdp2.wide_hud = layout;
}

static bool wide_frustum(const SaturnCpu *cpu, int32_t depth, int32_t lateral)
{
    unsigned native;
    const unsigned margin = saturn_machine_wide_margin(cpu->machine, &native);
    if (!margin || depth <= 0)
        return depth > lateral;

    /* The original comparison is depth > |camera X| - object radius.
       Widen the cone and retain the original bounding radius. */
    return (int64_t)depth * (native + 2 * margin) > (int64_t)lateral * native;
}

static unsigned wide_margin(const SaturnCpu *cpu)
{
    unsigned native_width;
    return saturn_machine_wide_margin(cpu->machine, &native_width);
}

bool saturn_sh2_wide_frustum(const Sh2Context *context, int32_t depth, int32_t lateral)
{
    return wide_frustum(context->user, depth, lateral);
}

unsigned saturn_sh2_wide_margin(const Sh2Context *context)
{
    return wide_margin(context->user);
}

#ifdef SATURNLLR_FUNCTION_CPU
bool saturn_function_wide_frustum(const Sh2FunctionContext *context, int32_t depth, int32_t lateral)
{
    return wide_frustum(context->user, depth, lateral);
}

unsigned saturn_function_wide_margin(const Sh2FunctionContext *context)
{
    return wide_margin(context->user);
}
#endif

bool saturn_machine_render_wide_frame(const SaturnMachine *machine, unsigned margin, unsigned side_layers,
                                       uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    const SaturnVdp1 *sprites = &machine->vdp1;
    const uint64_t start = saturn_perf_now();
#ifdef SATURNLLR_GPU_VIDEO
    unsigned buffer;
    SaturnVdp2 *backgrounds = saturn_machine_gpu_backgrounds(machine, &buffer);
    const bool ok = sprites->gpu && sprites->gpu->capture(sprites->gpu_user, backgrounds, buffer, margin,
                                                          side_layers, rgb, capacity, width, height);
#else
    const unsigned index = sprites->draw_buffer ^ 1;
    const uint8_t *wide = sprites->wide_frames;
    if (wide)
        wide += index * SATURN_VDP1_WIDE_FRAME_SIZE;
    const bool ok = saturn_vdp2_render_wide(&machine->vdp2, sprites->framebuffer[index], wide, margin, side_layers,
                                            rgb, capacity, width, height);
#endif
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    return ok;
}

struct SaturnMachineState {
    const SaturnMachine *owner;
#ifdef SATURNLLR_FUNCTION_CPU
    uint8_t *binding;
    size_t binding_count;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    uint8_t *framebuffers;
#endif
    SaturnMachine machine;
};

static bool park_function_cpus(SaturnMachine *machine)
{
#ifdef SATURNLLR_FUNCTION_CPU
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &machine->cpu[i];
        if (cpu->fiber && cpu->function.fault_delay_pending)
            return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &machine->cpu[i];
        if (!cpu->fiber)
            continue;
        if (cpu->interpreter_fallback) {
            /* The interpreter owns the state; the parked fiber is stale and is only ever destroyed. */
            saturn_function_fiber_destroy(cpu->fiber);
            cpu->fiber = NULL;
            continue;
        }
        /* A fiber's host stack cannot be kept: publish its registers and restart from them on the next turn. */
        charge_function(cpu);
        publish_function(cpu, &cpu->context.state);
        clear_function_execution(cpu);
    }
#else
    (void)machine;
#endif
    return true;
}

#ifdef SATURNLLR_GPU_VIDEO
/* A loaded machine's video memory is not what the interface last received: its rasters and
   uploads start over from the loaded contents. */
static void restart_video_uploads(SaturnMachine *machine)
{
    saturn_vdp1_mark_vram(&machine->vdp1, 0, sizeof(machine->vdp1.vram));
    saturn_vdp2_mark_vram(&machine->vdp2, 0, sizeof(machine->vdp2.vram));
    machine->vdp2.cram_upload_needed = true;
}
#endif

SaturnMachineState *saturn_machine_save_state(SaturnMachine *machine)
{
    if (!machine || !park_function_cpus(machine))
        return NULL;
    SaturnMachineState *state = malloc(sizeof(*state));
    if (!state)
        return NULL;
    state->owner = machine;
#ifdef SATURNLLR_GPU_VIDEO
    state->framebuffers = NULL;
#endif
    memcpy(&state->machine, machine, sizeof(*machine));
#ifdef SATURNLLR_GPU_VIDEO
    /* The interface owns the VDP1 frames: the snapshot holds a copy to hand back on a load. */
    if (machine->vdp1.gpu && machine->vdp1.gpu->framebuffers) {
        const uint8_t *frames = machine->vdp1.gpu->framebuffers(machine->vdp1.gpu_user);
        if (!frames) {
            free(state);
            return NULL;
        }
        state->framebuffers = malloc(2 * SATURN_VDP1_FRAME_SIZE);
        if (!state->framebuffers) {
            free(state);
            return NULL;
        }
        memcpy(state->framebuffers, frames, 2 * SATURN_VDP1_FRAME_SIZE);
    }
#endif
#ifdef SATURNLLR_FUNCTION_CPU
    state->binding_count = machine->functions.binding ? machine->functions.count : 0;
    state->binding = NULL;
    if (state->binding_count) {
        state->binding = malloc(state->binding_count);
        if (!state->binding) {
#ifdef SATURNLLR_GPU_VIDEO
            free(state->framebuffers);
#endif
            free(state);
            return NULL;
        }
        memcpy(state->binding, machine->functions.binding, state->binding_count);
    }
#endif
    return state;
}

/* A failed load leaves the machine valid and owning exactly the allocations it owned before:
   every step that can refuse happens before the machine changes, and the one fallible step
   after the copy, the sound lookup rebuild, runs in the machine's own table, which a failed
   rebuild keeps allocated and installed. */
bool saturn_machine_load_state(SaturnMachine *machine, const SaturnMachineState *state)
{
    if (!machine || !state || state->owner != machine)
        return false;
#ifdef SATURNLLR_FUNCTION_CPU
    if (state->binding_count != (machine->functions.binding ? machine->functions.count : 0))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        clear_function_execution(&machine->cpu[i]);
#endif
#ifdef SATURNLLR_GPU_VIDEO
    /* The saved frames go back through the interface that owns them before the machine
       changes, so a refused restore leaves the machine exactly as it was. */
    if (state->framebuffers &&
        (!machine->vdp1.gpu || !machine->vdp1.gpu->restore ||
         !machine->vdp1.gpu->restore(machine->vdp1.gpu_user, state->framebuffers)))
        return false;
#endif
    /* Host plumbing set since the save stays as it is now: sinks, input, presentation. */
    const SaturnPadPoll pad_poll = machine->pad_poll, smpc_pad_poll = machine->smpc.pad_poll;
    void *const pad_user = machine->pad_user, *const smpc_pad_user = machine->smpc.pad_user;
    const SaturnCdCommandSink cd_command_sink = machine->cd_command_sink, cd_sink = machine->cd.command_sink;
    void *const cd_command_user = machine->cd_command_user, *const cd_user = machine->cd.command_user;
    const SaturnAudioSink audio_sink = machine->audio_sink;
    void (*const sound_sink)(void *, int16_t, int16_t) = machine->sound.audio_sink;
    void *const audio_user = machine->audio_user, *const sound_user = machine->sound.audio_user;
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    const SaturnSh2MissSink miss_sink = machine->miss_sink;
    void *const miss_user = machine->miss_user;
#endif
    const unsigned target_width = machine->video_target_width, target_height = machine->video_target_height;
    const unsigned margin_320 = machine->video_margin_320, margin_352 = machine->video_margin_352;
    const bool wide_quad_x = machine->wide_quad_x;
#ifndef SATURNLLR_GPU_VIDEO
    const bool wide_timing = machine->vdp1.wide_timing;
    uint8_t *const wide_frames = machine->vdp1.wide_frames;
#else
    const SaturnGpuVideoOps *const gpu = machine->vdp1.gpu;
    void *const gpu_user = machine->vdp1.gpu_user;
#endif
    const SaturnWideHudLayout *const wide_hud = machine->vdp2.wide_hud;
#ifdef SATURNLLR_FUNCTION_CPU
    /* The compiled-code tables belong to the live machine; only the saved contents come back. */
    const Sh2FunctionCode *const *const function_code = machine->functions.code;
    const size_t function_count = machine->functions.count;
    uint8_t *const function_binding = machine->functions.binding;
    const SaturnFunctionHandoff *const function_handoffs = machine->functions.handoffs;
    const size_t function_handoff_count = machine->functions.handoff_count;
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
    /* The compiled sound lookup belongs to the live machine; its allocation stays here. */
    const M68kStepEntry **const bound_code = machine->sound.bound_code;
    const size_t bound_words = machine->sound.bound_words, bound_ram_bytes = machine->sound.bound_ram_bytes;
#endif

    memcpy(machine, &state->machine, sizeof(*machine));

    machine->pad_poll = pad_poll;
    machine->pad_user = pad_user;
    machine->smpc.pad_poll = smpc_pad_poll;
    machine->smpc.pad_user = smpc_pad_user;
    machine->cd_command_sink = cd_command_sink;
    machine->cd_command_user = cd_command_user;
    machine->cd.command_sink = cd_sink;
    machine->cd.command_user = cd_user;
    machine->audio_sink = audio_sink;
    machine->audio_user = audio_user;
    machine->sound.audio_sink = sound_sink;
    machine->sound.audio_user = sound_user;
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    machine->miss_sink = miss_sink;
    machine->miss_user = miss_user;
#endif
    machine->video_target_width = target_width;
    machine->video_target_height = target_height;
    machine->video_margin_320 = margin_320;
    machine->video_margin_352 = margin_352;
    machine->wide_quad_x = wide_quad_x;
#ifndef SATURNLLR_GPU_VIDEO
    machine->vdp1.wide_timing = wide_timing;
    machine->vdp1.wide_frames = wide_frames;
#else
    machine->vdp1.gpu = gpu;
    machine->vdp1.gpu_user = gpu_user;
#endif
    machine->vdp2.wide_hud = wide_hud;
#ifdef SATURNLLR_FUNCTION_CPU
    machine->functions.code = function_code;
    machine->functions.count = function_count;
    machine->functions.binding = function_binding;
    machine->functions.handoffs = function_handoffs;
    machine->functions.handoff_count = function_handoff_count;
    if (state->binding_count)
        memcpy(machine->functions.binding, state->binding, state->binding_count);
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
    /* The compiled sound lookup belongs to the live machine; its allocation stays here. */
    machine->sound.bound_code = bound_code;
    machine->sound.bound_words = bound_words;
    machine->sound.bound_ram_bytes = bound_ram_bytes;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    restart_video_uploads(machine);
#endif
    /* Compiled sound and DSP steps are looked up again for the restored memory. */
    machine->sound.dsp_program_dirty = true;
#ifdef SATURNLLR_BLOCK_AUDIO
    if (!saturn_scsp_bind_code(&machine->sound))
        return false;
#endif
    return true;
}

void saturn_machine_free_state(SaturnMachineState *state)
{
    if (!state)
        return;
#ifdef SATURNLLR_FUNCTION_CPU
    free(state->binding);
#endif
#ifdef SATURNLLR_GPU_VIDEO
    free(state->framebuffers);
#endif
    free(state);
}

enum { STATE_FILE_VERSION = 2, STATE_FILE_PREFIX = 24 };

typedef struct {
    char magic[16];
    uint32_t version, header_bytes;
    uint32_t options, reserved;
    uint64_t machine_bytes, binding_count, framebuffers_bytes, payload_hash, bios_hash, disc_hash;
    char machine[16], engine[64], title[64], build[192];
} StateFileHeader;

static const char state_file_magic[16] = "SATURNLLR-STATE";

static uint32_t state_file_options(void)
{
    /* Compile-time choices that change the machine's layout or behaviour. */
    uint32_t options = 0;
#ifdef SATURNLLR_FUNCTION_CPU
    options |= 1u << 0;
#endif
#ifdef SATURNLLR_SH2_INTERPRETER
    options |= 1u << 1;
#endif
#ifdef SATURNLLR_DIRECT_DISC
    options |= 1u << 2;
#endif
#ifdef SATURNLLR_DIRECT_BOOT
    options |= 1u << 3;
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
    options |= 1u << 4;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    options |= 1u << 5;
#endif
#ifdef SATURNLLR_BOARD_DEADLINES
    options |= 1u << 6;
#endif
#ifdef SATURNLLR_FRT_WAIT_HLE
    options |= 1u << 7;
#endif
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    options |= 1u << 8;
#endif
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    options |= 1u << 9;
#endif
    return options;
}

static uint64_t state_file_hash(uint64_t hash, const void *data, size_t bytes)
{
    const uint8_t *byte = data;
    for (size_t i = 0; i < bytes; ++i)
        hash = (hash ^ byte[i]) * UINT64_C(0x100000001b3);
    return hash;
}

static void state_file_text(char *field, size_t size, const char *text)
{
    memset(field, 0, size);
    if (text)
        strncpy(field, text, size - 1);
}

static void state_file_identity(const SaturnMachine *machine, const SaturnStateIdentity *identity, StateFileHeader *header)
{
    memset(header, 0, sizeof(*header));
    memcpy(header->magic, state_file_magic, sizeof(header->magic));
    header->version = STATE_FILE_VERSION;
    header->header_bytes = sizeof(*header);
    header->options = state_file_options();
    header->machine_bytes = sizeof(SaturnMachine);
#ifdef SATURNLLR_FUNCTION_CPU
    header->binding_count = machine->functions.binding ? machine->functions.count : 0;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    /* The interface owns the frames: a file carries their contents when it is attached. */
    header->framebuffers_bytes = machine->vdp1.gpu ? 2 * SATURN_VDP1_FRAME_SIZE : 0;
#endif
    const uint64_t basis = UINT64_C(0xcbf29ce484222325);
    header->bios_hash = machine->bios ? state_file_hash(basis, machine->bios, SATURN_BIOS_SIZE) : 0;
    header->disc_hash = state_file_hash(basis, &machine->disc.layout, sizeof(machine->disc.layout));
    state_file_text(header->machine, sizeof(header->machine), "saturn");
    state_file_text(header->engine, sizeof(header->engine), identity ? identity->engine : NULL);
    state_file_text(header->title, sizeof(header->title), identity ? identity->title : NULL);
    state_file_text(header->build, sizeof(header->build), identity ? identity->build : NULL);
}

bool saturn_machine_write_state_file(const SaturnMachine *machine, const SaturnMachineState *state,
                                     const SaturnStateIdentity *identity, FILE *file)
{
    if (!machine || !state || state->owner != machine || !file)
        return false;
    StateFileHeader header;
    state_file_identity(machine, identity, &header);
    uint64_t hash = state_file_hash(UINT64_C(0xcbf29ce484222325), &state->machine, sizeof(state->machine));
#ifdef SATURNLLR_FUNCTION_CPU
    if (state->binding_count != header.binding_count)
        return false;
    hash = state_file_hash(hash, state->binding, state->binding_count);
#endif
#ifdef SATURNLLR_GPU_VIDEO
    if ((state->framebuffers != NULL) != (header.framebuffers_bytes != 0))
        return false;
    if (state->framebuffers)
        hash = state_file_hash(hash, state->framebuffers, header.framebuffers_bytes);
#endif
    header.payload_hash = hash;
    bool ok = fwrite(&header, sizeof(header), 1, file) == 1 &&
              fwrite(&state->machine, sizeof(state->machine), 1, file) == 1;
#ifdef SATURNLLR_FUNCTION_CPU
    if (ok && state->binding_count)
        ok = fwrite(state->binding, state->binding_count, 1, file) == 1;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    if (ok && state->framebuffers)
        ok = fwrite(state->framebuffers, header.framebuffers_bytes, 1, file) == 1;
#endif
    return ok && fflush(file) == 0;
}

/* A file holds another process's addresses: every pointer comes back from the live machine, and the CD block views
   its sectors again by FAD. Caches that rebind by themselves are cleared. */
static const char *relocate_state(SaturnMachine *image, const SaturnMachine *live)
{
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    image->miss_sink = live->miss_sink;
    image->miss_user = live->miss_user;
#endif
    image->bios = live->bios;
    image->firmware = live->firmware;
    image->copies = live->copies;
    image->copy_count = live->copy_count;
    image->ram_catalogs = live->ram_catalogs;
    image->ram_catalog_count = live->ram_catalog_count;
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    image->native_dispatch = live->native_dispatch;
#endif
#ifdef SATURNLLR_FUNCTION_CPU
    image->functions.code = live->functions.code;
    image->functions.count = live->functions.count;
    image->functions.binding = live->functions.binding;
    image->functions.handoffs = live->functions.handoffs;
    image->functions.handoff_count = live->functions.handoff_count;
#endif
    image->sound_program = live->sound_program;
    image->additional_sound_programs = live->additional_sound_programs;
    image->additional_sound_program_count = live->additional_sound_program_count;
    image->dsp_catalog = live->dsp_catalog;
    image->scu_dsp_catalog = live->scu_dsp_catalog;
    image->pad_poll = live->pad_poll;
    image->pad_user = live->pad_user;
    image->disc = live->disc;
#ifdef SATURNLLR_DIRECT_BOOT
    image->boot_error = live->boot_error;
#endif
    image->cd_command_sink = live->cd_command_sink;
    image->cd_command_user = live->cd_command_user;
    image->audio_sink = live->audio_sink;
    image->audio_user = live->audio_user;
    image->profile = live->profile;
    image->execution = live->execution;
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &image->cpu[i];
        cpu->machine = live->cpu[i].machine;
        cpu->context.bus = live->cpu[i].context.bus;
        cpu->context.user = live->cpu[i].context.user;
#ifdef SATURNLLR_FUNCTION_CPU
        cpu->function = (Sh2FunctionContext){0};
        cpu->fiber = NULL;
#endif
    }
    image->scu.dsp.catalog = live->scu.dsp.catalog;
#ifdef SATURNLLR_FUNCTION_CPU
    image->scu.dsp.bound = NULL;
    image->scu.dsp_event.next.catalog = live->scu.dsp_event.next.catalog;
    image->scu.dsp_event.next.bound = NULL;
#endif
    image->smpc.pad_poll = live->smpc.pad_poll;
    image->smpc.pad_user = live->smpc.pad_user;
    image->vdp1.profile = live->vdp1.profile;
#ifndef SATURNLLR_GPU_VIDEO
    image->vdp1.wide_frames = live->vdp1.wide_frames;
#else
    image->vdp1.gpu = live->vdp1.gpu;
    image->vdp1.gpu_user = live->vdp1.gpu_user;
#endif
    image->vdp2.profile = live->vdp2.profile;
    image->vdp2.wide_hud = live->vdp2.wide_hud;

    SaturnCdBlock *cd = &image->cd;
    cd->source = live->cd.source;
    cd->command_sink = live->cd.command_sink;
    cd->command_user = live->cd.command_user;
    cd->profile = live->cd.profile;
#ifdef SATURNLLR_DIRECT_DISC
    const SaturnDiscSource *disc = cd->source;
    for (unsigned i = 0; i < SATURN_CD_BUFFERS; ++i)
        cd->sectors[i].raw = NULL;
    for (unsigned p = 0; p < SATURN_CD_SELECTORS; ++p) {
        const SaturnCdPartition *partition = &cd->partitions[p];
        if (partition->count > SATURN_CD_BUFFERS)
            return "damaged state file";
        for (unsigned k = 0; k < partition->count; ++k) {
            const unsigned slot = partition->slots[k];
            if (slot >= SATURN_CD_BUFFERS || !disc || !disc->view_sector)
                return "damaged state file";
            cd->sectors[slot].raw = disc->view_sector(disc->user, cd->sectors[slot].fad);
            if (!cd->sectors[slot].raw)
                return "the disc does not hold this state's sectors";
        }
    }
    for (unsigned i = 0; i < SATURN_CD_AUDIO_SECTORS; ++i)
        cd->audio[i] = NULL;
    if (cd->audio_head >= SATURN_CD_AUDIO_SECTORS || cd->audio_count > SATURN_CD_AUDIO_SECTORS)
        return "damaged state file";
    for (unsigned i = 0; i < cd->audio_count; ++i) {
        const unsigned slot = (cd->audio_head + i) % SATURN_CD_AUDIO_SECTORS;
        cd->audio[slot] = disc && disc->view_sector ? disc->view_sector(disc->user, cd->audio_fad[slot]) : NULL;
        if (!cd->audio[slot])
            return "the disc does not hold this state's sectors";
    }
#endif

    SaturnScsp *sound = &image->sound;
    sound->dsp_catalog = live->sound.dsp_catalog;
#ifdef SATURNLLR_BLOCK_AUDIO
    sound->dsp_block = live->sound.dsp_block;
    /* The lookup belongs to the machine that built it: a file carries no table, and the load
       binds its entries again from the restored sound RAM. */
    sound->bound_code = NULL;
    sound->bound_words = sound->bound_ram_bytes = 0;
#else
    memcpy(sound->dsp_steps, live->sound.dsp_steps, sizeof(sound->dsp_steps));
#endif
    sound->dsp_program_dirty = true; /* Its compiled DSP steps are looked up again for the loaded program. */
    const M68kStepState sound_cpu = sound->cpu.state;
    sound->cpu = live->sound.cpu;
    sound->cpu.state = sound_cpu;
    sound->program = live->sound.program;
    sound->additional_programs = live->sound.additional_programs;
    sound->additional_program_count = live->sound.additional_program_count;
    sound->profile = live->sound.profile;
    sound->external_source = live->sound.external_source;
    sound->external_user = live->sound.external_user;
    sound->audio_sink = live->sound.audio_sink;
    sound->audio_user = live->sound.audio_user;
    return NULL;
}

SaturnMachineState *saturn_machine_read_state_file(SaturnMachine *machine, const SaturnStateIdentity *identity,
                                                   FILE *file, const char **reason)
{
    const char *why = NULL;
    SaturnMachineState *state = NULL;
    StateFileHeader header, expected;
    if (!machine || !file)
        why = "no machine or no file";
    if (!why) {
        state_file_identity(machine, identity, &expected);
        memset(&header, 0, sizeof(header));
        if (fread(&header, 1, STATE_FILE_PREFIX, file) != STATE_FILE_PREFIX ||
            memcmp(header.magic, state_file_magic, sizeof(header.magic)))
            why = "not a saturnllr state file";
        else if (header.version != STATE_FILE_VERSION)
            why = "a state file of another format version";
        else if (header.header_bytes != sizeof(header) ||
                 fread((char *)&header + STATE_FILE_PREFIX, 1, sizeof(header) - STATE_FILE_PREFIX, file) !=
                 sizeof(header) - STATE_FILE_PREFIX)
            why = "damaged state file";
        else if (memcmp(header.machine, expected.machine, sizeof(header.machine)))
            why = "a state of another machine";
        else if (memcmp(header.title, expected.title, sizeof(header.title)))
            why = "a state of another game";
        else if (header.options != expected.options || header.machine_bytes != expected.machine_bytes ||
                 header.binding_count != expected.binding_count ||
                 header.framebuffers_bytes != expected.framebuffers_bytes ||
                 memcmp(header.engine, expected.engine, sizeof(header.engine)) ||
                 memcmp(header.build, expected.build, sizeof(header.build)))
            why = "a state of another engine build";
        else if (header.bios_hash != expected.bios_hash)
            why = "a state made with another BIOS";
        else if (header.disc_hash != expected.disc_hash)
            why = "a state of another disc";
    }
    if (!why) {
        state = calloc(1, sizeof(*state));
        if (!state)
            why = "out of memory";
    }
#ifdef SATURNLLR_FUNCTION_CPU
    if (!why && header.binding_count && !(state->binding = malloc(header.binding_count)))
        why = "out of memory";
    if (state)
        state->binding_count = why ? 0 : header.binding_count;
#endif
#ifdef SATURNLLR_GPU_VIDEO
    if (!why && header.framebuffers_bytes && !(state->framebuffers = malloc(header.framebuffers_bytes)))
        why = "out of memory";
#endif
    if (!why) {
        uint64_t hash = UINT64_C(0xcbf29ce484222325);
        bool ok = fread(&state->machine, sizeof(state->machine), 1, file) == 1;
        hash = state_file_hash(hash, &state->machine, sizeof(state->machine));
#ifdef SATURNLLR_FUNCTION_CPU
        if (ok && state->binding_count) {
            ok = fread(state->binding, state->binding_count, 1, file) == 1;
            hash = state_file_hash(hash, state->binding, state->binding_count);
        }
#endif
#ifdef SATURNLLR_GPU_VIDEO
        if (ok && state->framebuffers) {
            ok = fread(state->framebuffers, header.framebuffers_bytes, 1, file) == 1;
            hash = state_file_hash(hash, state->framebuffers, header.framebuffers_bytes);
        }
#endif
        if (!ok || fgetc(file) != EOF || hash != header.payload_hash)
            why = "damaged state file";
        else
            why = relocate_state(&state->machine, machine);
    }
    if (why) {
        saturn_machine_free_state(state);
        if (reason)
            *reason = why;
        return NULL;
    }
    state->owner = machine;
    return state;
}
