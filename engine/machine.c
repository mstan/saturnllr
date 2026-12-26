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
#ifdef SATURNLLR_FUNCTION_CPU
#include "native_misses.h"
#endif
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

#include "saturnllr/wide_sites.h"
#include "function_patterns.h"

#include <inttypes.h>
#include <math.h>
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
    unsigned speed_rest; /* Clocks of work that do not fill one of the board yet. */
#ifdef SATURNLLR_FUNCTION_CPU
    Sh2FunctionContext function;
    SaturnFunctionFiber *fiber, *idle_fiber; /* idle_fiber: the last one, for the next start. */
    Sh2StepResult result;
    bool dispatch_resume, interpreter_fallback;
    uint32_t miss_pc;
    SaturnNativeMissReason miss_reason;
    /* The module whose native code this CPU is executing, the entry last resolved for a
       transfer into another one, and the module a code-write miss is about. */
    size_t module, resolved_module, miss_module;
    Sh2Function resolved;
    bool module_tail;
    /* The open episode, then the origin of the interpreted code that last
       entered a native function and whether that function has returned. */
    uint64_t episode_start;
    SaturnNativeMissReason episode_reason, episode_origin, caller_origin;
    bool caller_interpreted, miss_returned;
    SaturnMissedEntry miss_entry;
    /* The handler this CPU's native code started in took over from here. */
    bool interrupted;
    uint32_t interrupted_pc;
    /* The row of the last arrival at code without native code, plus one, and the count then. */
    size_t miss_row;
    uint64_t miss_start;
    bool native_store; /* A generated store is on its way to the bus. */
    /* The slice ended at a stop outside compiled code: context.state is this SH-2, and its transfers and interrupts come next. */
    bool parked;
    bool miss_stop;       /* The arrival at the missing code is a stop. */
    uint64_t slice_clock; /* When the slice began. */
    uint64_t entry_steps; /* The instruction count of an entry that is no stop, or UINT64_MAX. */
    /* Byte copies whose time is spent, and which wait for the next slice to put the bytes there. */
    struct { uint32_t pc, stack, to, from, bytes; } copies[4];
    unsigned next_copy;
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
    bool scu_dma_access;           /* The SCU's own transfer is on the bus (wait_scu_dma). */
#ifdef SATURNLLR_FUNCTION_CPU
    SaturnFunctionImages functions;
    SaturnNativeMisses misses;
    SaturnDigitalPad latched_pads[2];
    uint64_t event_clock;
    bool event_pending;
#endif
    const M68kStepModule *sound_program;
    const M68kStepModule *const *additional_sound_programs;
    size_t additional_sound_program_count;
    const SaturnScspDspCatalog *dsp_catalog;
    const SaturnScuDspCatalog *scu_dsp_catalog;
    uint8_t low_ram[WORK_RAM_SIZE];
    uint8_t high_ram[WORK_RAM_SIZE];
    uint8_t *title_ram; /* NULL until a title asks for it. */
    unsigned title_speed, speed, next_speed; /* title_speed while the picture is wide, or else 1. The next one starts with a turn. */
    uint8_t backup[SATURN_BACKUP_RAM_SIZE];
    uint64_t backup_writes;
#ifdef SATURNLLR_DIRECT_BOOT
    bool backup_initialized, application_ended;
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
    const SaturnWideTitle *wide_title;
    const SaturnWideScene *wide_scene;
    SaturnWideReport wide_report;
    uint8_t wide_seen[256]; /* By index into the title's sites: 1 widened, 2 refused, by the instruction step. */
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

/* The SH7604 drives A26 to A0 and its chip selects from A26 and A25 (hardware manual, tables 7.1 and 8.2). A31 to
   A29 choose the area: 000 is cached and 001 passes the cache. A28 and A27 reach nothing, so each external address
   repeats every 128 MB of both areas. The manual reserves the repeats; published hardware tests found them. */
#define EXTERNAL_MIRRORS UINT32_C(0x38000000)

static bool external_address(uint32_t address, uint32_t *physical)
{
    *physical = address & ~EXTERNAL_MIRRORS;
    return *physical < UINT32_C(0x08000000);
}

/* A28 and A27 stay in the cache's tag, so a repeat has lines of its own. */
static bool cached_address(uint32_t address)
{
    return address >> 29 == 0;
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

static uint8_t *title_memory(const SaturnMachine *machine, uint32_t physical)
{
    return machine->title_ram && physical >= SATURN_TITLE_RAM && physical < SATURN_TITLE_RAM + SATURN_TITLE_RAM_SIZE
           ? machine->title_ram + (physical - SATURN_TITLE_RAM) : NULL;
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

/* The board's clocks that an SH-2 needs for its own: saturn_machine_set_speed. */
static uint64_t clocks_for(SaturnCpu *cpu, uint64_t work)
{
    const unsigned speed = cpu->machine->speed;
    if (speed < 2)
        return work;
    const uint64_t total = cpu->speed_rest + work;
    cpu->speed_rest = (unsigned)(total % speed);
    return total / speed;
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
    cpu->stats.elapsed_clocks += clocks_for(cpu, wait);
    sh7604_bsc_advance(&cpu->bsc, wait);
    return true;
}

static bool scu_dma_read(void *user, uint32_t address, unsigned size, uint32_t *value);
static bool scu_dma_write(void *user, uint32_t address, unsigned size, uint32_t value);

/* The SCU's A and B buses carry one transfer at a time: a processor's access there waits for a running SCU DMA to finish. PowerSlave
   starts the copy of its drawing list, then writes the list's end over the copy's last entry. */
static void wait_scu_dma(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    SaturnScu *scu = &machine->scu;
    if (machine->scu_dma_access || !scu->dma_deadline || !(scu->dma[0].active || scu->dma[1].active || scu->dma[2].active))
        return;
    uint64_t end = cpu->stats.elapsed_clocks;
    while (scu->dma_deadline) {
        if (scu->dma_deadline > end)
            end = scu->dma_deadline;
        saturn_scu_advance_dma(scu, end, 0, scu_dma_read, scu_dma_write, cpu);
    }
    const uint64_t wait = end - cpu->stats.elapsed_clocks;
    cpu->stats.elapsed_clocks = end;
    sh7604_bsc_advance(&cpu->bsc, (unsigned)wait);
#ifdef SATURNLLR_BOARD_DEADLINES
    machine->board_deadline = 0;
#endif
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
            if (cached_address(address) && sh7604_cache_read(&cpu->cache, &cpu->system,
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
        if (physical >= 0x02000000 && physical < 0x05fe0000)
            wait_scu_dma(cpu);
        if (!instruction && physical >= 0x02000000 && physical < 0x05000000) {
            /* No cartridge drives the data lines on A-bus CS0 and CS1. */
            const uint8_t *extra = title_memory(machine, physical);
            *value = extra ? saturn_read_be(extra, size) : UINT32_MAX >> (32 - 8 * size);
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

#ifndef SATURNLLR_FUNCTION_CPU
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
#endif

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

static Sh2BusResult write_data(void *user, uint32_t address, unsigned size, uint32_t value);
static Sh2BusResult write_data_from(void *user, SaturnCodeWriter kind, uint32_t address, unsigned size, uint32_t value);

static uint32_t dmac_address(uint32_t address)
{
    /* The controller bypasses the cache: a cached-area address goes to the cache-through mirror. */
    return cached_address(address) ? address | 0x20000000 : address;
}

static Sh2BusResult dmac_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    return read(user, dmac_address(address), size, false, true, value);
}

static Sh2BusResult dmac_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    return write_data_from(user, SATURN_WRITER_MASTER_DMAC, dmac_address(address), size, value);
}

enum { DMAC_TRANSFER_END = 2, DMAC_INTERRUPT_ENABLE = 4 };

/* A finished channel with its interrupt enabled holds the request until the guest clears
 * TE, like the timer flags hold theirs. Channel zero wins the tie, like the transfers. */
static uint8_t dmac_interrupt_vector(const SaturnCpu *cpu)
{
    for (unsigned i = 0; i < SH7604_DMAC_CHANNELS; ++i)
        if ((cpu->dmac.channels[i].control & (DMAC_TRANSFER_END | DMAC_INTERRUPT_ENABLE)) ==
            (DMAC_TRANSFER_END | DMAC_INTERRUPT_ENABLE))
            return (uint8_t)(cpu->dmac.channels[i].vector & 0x7f);
    return 0;
}

/* Arbitrate the on-chip DMAC and FRT requests against the best interrupt so far.
 * A source replaces it only at strictly higher priority, so with both pending at
 * one IPR level the DMAC wins, also over the watchdog in step_cpu (SH7604 manual, table 5.4).
 * This is the single rule for both execution providers, so the winner does not
 * depend on them. */
static unsigned onchip_interrupt(SaturnCpu *cpu, unsigned priority, uint8_t *vector, bool *internal)
{
    const unsigned dmac_priority = (cpu->system.interrupt_priority_a >> 8) & 15;
    const uint8_t dmac_vector = dmac_priority > priority ? dmac_interrupt_vector(cpu) : 0;
    if (dmac_vector) {
        priority = dmac_priority;
        *vector = dmac_vector;
        *internal = true;
    }
    const unsigned frt_priority = (cpu->system.interrupt_priority_b >> 8) & 15;
    const unsigned frt = frt_priority > priority ? sh7604_frt_interrupt_flags(&cpu->frt, cpu->stats.elapsed_clocks) : 0;
    if (frt) {
        priority = frt_priority;
        *vector = (uint8_t)(frt & 0x80 ? cpu->system.interrupt_vectors[2] >> 8 :
                            frt & 0x0c ? cpu->system.interrupt_vectors[2] & 127 :
                            cpu->system.interrupt_vectors[3] >> 8);
        *internal = true;
    }
    return priority;
}

static void run_dmac(SaturnCpu *cpu)
{
    /* Auto-request channels run whenever the board advances this CPU; the Saturn wires no DREQ
     * to the SH-2s. A busy bus answer leaves the transfer pending for the next advance, and a
     * bus error ends the channel through the controller's address error flag. */
    const Sh2Bus bus = {.read = dmac_read, .write = dmac_write};
    for (;;) {
        const unsigned channel = sh7604_dmac_next(&cpu->dmac, 0);
        if (channel == SH7604_DMAC_NONE || sh7604_dmac_step(&cpu->dmac, channel, &bus, cpu) != SH2_BUS_OK)
            return;
    }
}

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
    /* The 7604 has no register at FE30, between the timer and INTC.
       A byte store here during DMA initialization has no receiver. */
    if (size == 1 && address == UINT32_C(0xfffffe30))
        return true;
    if (sh7604_dmac_write(&cpu->dmac, address, size, value))
        return true;
    if (sh7604_cache_address_write(&cpu->cache, &cpu->system, address, size, value) ||
        sh7604_bsc_write(&cpu->bsc, address, size, value) ||
        sh7604_cache_purge_write(&cpu->cache, address, size) ||
        sh7604_cache_array_write(&cpu->cache, address, size, value) ||
        sh7604_frt_write(&cpu->frt, address, size, cpu->stats.elapsed_clocks, value) ||
        sh7604_divu_write(&cpu->divu, address, size, cpu->stats.elapsed_clocks, value, &wait)) {
        cpu->stats.elapsed_clocks += clocks_for(cpu, wait);
        sh7604_bsc_advance(&cpu->bsc, wait);
        return true;
    }
    const Sh7604SystemWrite system = sh7604_system_write(&cpu->system, address, size, value);
    if (system == SH7604_SYSTEM_CACHE_PURGE)
        sh7604_cache_purge(&cpu->cache);
    if (system == SH7604_SYSTEM_REJECTED)
        return false;
    if (system != SH7604_SYSTEM_UNMAPPED)
        return true;
    uint16_t mode;
    if (sh7604_sdram_mode_write(address, size, &mode)) {
        cpu->machine->sdram_mode = mode;
        return true;
    }
    /* A word written to the 8-bit on-chip module area (0xFFFFFE00-0xFFFFFEFF) is carried on the bus as two byte
       lanes, split by the shared SH7604 register layer: the even address takes the high byte. Guardian Heroes
       (MK-81035) writing 0x0000 to CCR at 0xFFFFFE92 at boot is the case that needs it. The register layer refuses
       an implemented lane whose value it cannot support, so both lanes are checked against a copy of the registers
       first: a refused lane fails the whole word with no partial effect. A byte lane with no register is ignored,
       as a byte write to it already is. */
    Sh7604SystemLane lanes[2];
    if (size == 2 && sh7604_system_word_lanes(address, (uint16_t)value, lanes)) {
        Sh7604System probe = cpu->system;
        if (sh7604_system_write(&probe, lanes[0].address, 1, lanes[0].value) == SH7604_SYSTEM_REJECTED ||
            sh7604_system_write(&probe, lanes[1].address, 1, lanes[1].value) == SH7604_SYSTEM_REJECTED)
            return false;
        const bool high = write_internal(cpu, lanes[0].address, 1, lanes[0].value);
        const bool low = write_internal(cpu, lanes[1].address, 1, lanes[1].value);
        return high || low;
    }
    return false;
}

#if defined(SATURNLLR_FUNCTION_CPU) || SATURNLLR_DEBUG_RINGS
/* The slave's kind directly follows the master's; the SCU and mods belong to neither. */
static SaturnCodeWriter code_writer(const SaturnCpu *cpu, SaturnCodeWriter kind)
{
    const bool slave = kind < SATURN_WRITER_SCU_DMA && cpu == &cpu->machine->cpu[SATURN_SLAVE];
    return (SaturnCodeWriter)(kind + slave);
}
#endif

#ifdef SATURNLLR_FUNCTION_CPU
/* Before a store over guarded words. Its bytes are complete, so a value that is only whole
   once all of them are written is judged as that value. */
static void store_code(SaturnMachine *machine, unsigned bank, uint32_t offset, size_t size, const uint8_t *input,
                       const SaturnNativeWrite *write)
{
    size_t executing[2];
    for (unsigned i = 0; i < 2; ++i) {
        const SaturnCpu *cpu = &machine->cpu[i];
        const bool native = cpu->fiber && !cpu->interpreter_fallback && (i == SATURN_MASTER || machine->slave_running);
        executing[i] = native ? cpu->module : SATURN_NO_FUNCTION_MODULE;
    }
    saturn_function_images_store(&machine->functions, bank, offset, size, bank ? machine->high_ram : machine->low_ram,
                                 input, write, executing);
}

/* The instruction behind a store. Transfers and an interrupt's register push have none. */
static SaturnNativeWrite code_store(const SaturnCpu *cpu, SaturnCodeWriter kind, uint32_t address, unsigned size)
{
    SaturnNativeWrite write = {.address = address, .bytes = size, .writer = code_writer(cpu, kind),
                               .first_field = cpu->machine->frames};
    if (kind != SATURN_WRITER_MASTER)
        return write;
    if (cpu->interpreter_fallback) {
        /* The interpreter advances its PC only when the store retires. */
        if (!cpu->context.interrupt_stage) {
            write.pc = cpu->context.state.pc;
            write.pc_state = SATURN_WRITER_PC_KNOWN;
        }
    } else if (cpu->native_store) {
        write.pc = cpu->function.access_pc ? cpu->function.access_pc : cpu->function.pc;
        write.pc_state = cpu->function.access_pc ? SATURN_WRITER_PC_KNOWN : SATURN_WRITER_PC_PUBLISHED;
    }
    return write;
}
#else
/* Preparation follows the programs loaded into its code windows. */
static void record_code_store(SaturnMachine *machine, const SaturnCpu *cpu, SaturnCodeWriter kind, uint32_t physical,
                              unsigned size, uint32_t value)
{
#if SATURNLLR_DEBUG_RINGS
    /* The SH-2's PC stays on its instruction until the store retires. Transfers and an
       interrupt's register push have none. */
    const bool stepped = kind == SATURN_WRITER_MASTER && !cpu->context.interrupt_stage;
    const SaturnCodeWrite by = {.writer = code_writer(cpu, kind), .pc = stepped ? cpu->context.state.pc : 0,
                                .pc_state = stepped ? SATURN_WRITER_PC_KNOWN : SATURN_WRITER_PC_NONE};
    saturn_code_images_store(&machine->execution->code, physical >= 0x06000000, physical & (WORK_RAM_SIZE - 1), size, value, &by);
#else
    (void)machine;(void)cpu;(void)kind;(void)physical;(void)size;(void)value;
#endif
}
#endif

static Sh2BusResult write_data_from(void *user, SaturnCodeWriter kind, uint32_t address, unsigned size, uint32_t value)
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
            if (saturn_function_code_span(&machine->functions, bank, offset, size)) {
                /* Valid code writes take away the modules that own the words,
                   unless the module compiled what is written. A CPU that needs
                   changed code continues on the counted interpreter. */
                uint8_t input[4];
                saturn_write_be(input, size, value);
                const SaturnNativeWrite write = code_store(cpu, kind, address, size);
                store_code(machine, bank, offset, size, input, &write);
            }
#else
            record_code_store(machine, cpu, kind, physical, size, value);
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
            if (cached_address(address))
                sh7604_cache_write(&cpu->cache, &cpu->system, address, size, value);
            return SH2_BUS_OK;
        }
        if (physical >= 0x00180000 && physical < 0x00200000) {
            for (unsigned i = size; i != 0; --i) {
                const uint32_t lane = physical + i - 1;
                if (lane & 1) {
                    machine->backup[(lane >> 1) & (SATURN_BACKUP_RAM_SIZE - 1)] = (uint8_t)value;
                    ++machine->backup_writes;
#ifdef SATURNLLR_DIRECT_BOOT
                    machine->backup_initialized = true;
#endif
                }
                value >>= 8;
            }
            return SH2_BUS_OK;
        }
        /* The registers of a running transfer too: a game sets up its next copy while the last one still runs, and no copy is lost on the console.
           Only that level's registers are protected (SCU manual, 3.2), so another level is set up without a wait. */
        if (physical >= 0x02000000 && (physical < 0x05fe0000 ||
                                       (physical < 0x05fe0060 && machine->scu.dma[(physical - 0x05fe0000) >> 5].active)))
            wait_scu_dma(cpu);
        if (physical >= 0x02000000 && physical < 0x05000000) {
            /* The empty slot has no storage or registers. */
            uint8_t *extra = title_memory(machine, physical);
            if (extra)
                saturn_write_be(extra, size, value);
            return SH2_BUS_OK;
        }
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

#ifdef SATURNLLR_FUNCTION_CPU
static void destroy_fibers(SaturnCpu *cpu)
{
    saturn_function_fiber_destroy(cpu->fiber);
    saturn_function_fiber_destroy(cpu->idle_fiber);
    cpu->fiber = cpu->idle_fiber = NULL;
}

/* What the SH-2 was doing in compiled code is over. */
static void park_fiber(SaturnCpu *cpu)
{
    if (!cpu->fiber)
        return;
    saturn_function_fiber_destroy(cpu->idle_fiber);
    cpu->idle_fiber = cpu->fiber;
    cpu->fiber = NULL;
}
#endif

void saturn_machine_destroy(SaturnMachine *machine)
{
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
    if (machine)
        saturn_native_dispatch_destroy(machine->native_dispatch);
#endif
    if (machine) {
#ifdef SATURNLLR_FUNCTION_CPU
        for (unsigned i = 0; i < 2; ++i)
            destroy_fibers(&machine->cpu[i]);
        saturn_function_images_free(&machine->functions);
        saturn_native_misses_free(&machine->misses);
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
        saturn_scsp_release_code(&machine->sound);
#endif
#ifndef SATURNLLR_GPU_VIDEO
        free(machine->vdp1.wide_frames);
#endif
        free(machine->vdp1.added);
        free(machine->title_ram);
        free(machine->profile);
        saturn_execution_reset(machine->execution);
        free(machine->execution);
    }
    free(machine);
}

uint8_t *saturn_machine_work_ram(SaturnMachine *machine, uint32_t address, uint32_t size)
{
    uint32_t physical;
    if (!external_address(address, &physical))
        return NULL;
    if (physical >= 0x05c00000 && physical < 0x05c00000 + SATURN_VDP1_VRAM_SIZE)
        return size <= 0x05c00000 + SATURN_VDP1_VRAM_SIZE - physical ? machine->vdp1.vram + (physical - 0x05c00000) : NULL;
    return size <= WORK_RAM_SIZE - (physical & (WORK_RAM_SIZE - 1)) ? work_ram(machine, physical) : NULL;
}

#ifdef SATURNLLR_FUNCTION_CPU
/* The third area that compiled code reaches without a call. What a title adds is in use all the time, and the BIOS is not. */
static Sh2FunctionMemory third_area(SaturnMachine *machine)
{
    if (machine->title_ram)
        return (Sh2FunctionMemory){EXTERNAL_MIRRORS, SATURN_TITLE_RAM, SATURN_TITLE_RAM_SIZE, SATURN_TITLE_RAM_SIZE - 1,
                                   machine->title_ram, machine->title_ram, NULL};
    return (Sh2FunctionMemory){EXTERNAL_MIRRORS, 0, 0x00100000, SATURN_BIOS_SIZE - 1, machine->bios, NULL, NULL};
}
#endif

uint8_t *saturn_machine_title_ram(SaturnMachine *machine)
{
    if (!machine->title_ram) {
        machine->title_ram = calloc(1, SATURN_TITLE_RAM_SIZE);
#ifdef SATURNLLR_FUNCTION_CPU
        for (unsigned i = 0; i < 2; ++i)
            machine->cpu[i].function.mapped[2] = third_area(machine);
#endif
    }
    return machine->title_ram;
}

void saturn_machine_set_speed(SaturnMachine *machine, unsigned times)
{
    machine->title_speed = times ? times : 1;
    unsigned native;
    machine->next_speed = saturn_machine_wide_margin(machine, &native) ? machine->title_speed : 1;
}

unsigned saturn_machine_wide_shape(const SaturnMachine *machine)
{
    return machine->wide_title ? machine->video_margin_352 : 0;
}

SaturnAddedPolygon *saturn_machine_added_polygons(SaturnMachine *machine)
{
    if (!machine->vdp1.added)
        machine->vdp1.added = calloc(1, sizeof(*machine->vdp1.added));
    return machine->vdp1.added ? machine->vdp1.added->lists[machine->vdp1.added->filling].polygons : NULL;
}

void saturn_machine_add_drawing(SaturnMachine *machine, const SaturnAddedPlace *places, unsigned place_count,
                                unsigned polygons, unsigned left_out)
{
    SaturnAddedDrawing *added = machine->vdp1.added;
    if (!added)
        return;
    SaturnAddedList *list = &added->lists[added->filling];
    list->place_count = 0;
    for (unsigned i = 0; i < place_count; ++i) {
        SaturnAddedPlace place = places[i];
        place.address &= SATURN_VDP1_VRAM_SIZE - 32;
        if (list->place_count == SATURN_ADDED_PLACES || polygons > SATURN_ADDED_POLYGONS || place.first > polygons ||
            place.count > polygons - place.first || place.size > SATURN_ADDED_BYTES || place.from + place.size > 32) {
            left_out += place.count;
            continue;
        }
        list->places[list->place_count++] = place;
    }
    list->number = ++added->numbers;
    list->drawn = !list->place_count;
    added->report.lists += list->place_count != 0;
    added->report.polygons += polygons;
    added->report.left_out += left_out;
    if (polygons > added->report.most_polygons)
        added->report.most_polygons = polygons;
    /* The oldest list makes room for the next. */
    unsigned next = SATURN_ADDED_LISTS;
    for (unsigned i = 0; i < SATURN_ADDED_LISTS; ++i)
        if (i + 1 != added->drawing && (next == SATURN_ADDED_LISTS || added->lists[i].number < added->lists[next].number))
            next = i;
    added->report.undrawn += added->lists[next].number && !added->lists[next].drawn;
    added->lists[next].number = 0;
    added->filling = next;
}

void saturn_machine_added_report(const SaturnMachine *machine, SaturnAddedReport *report)
{
    *report = machine->vdp1.added ? machine->vdp1.added->report : (SaturnAddedReport){0};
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
    /* Rollback restores bytes, but invalidated bindings stay lazy. A live
       fiber proves its module again before it resumes. */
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
        if (size && saturn_function_code_span(&machine->functions, bank, offset, size)) {
            const SaturnNativeWrite write = {.address = (uint32_t)address, .bytes = (uint32_t)size,
                                             .writer = SATURN_WRITER_MOD, .first_field = machine->frames};
            store_code(machine, bank, offset, size, input, &write);
        }
    }
#else
    if (!sound) {
        uint32_t physical;
        external_address((uint32_t)address, &physical);
        for (size_t i = 0; i < size;) {
            const unsigned unit = !((physical + i) & 1) && size - i > 1 ? 2 : 1;
            record_code_store(machine, NULL, SATURN_WRITER_MOD, physical + (uint32_t)i, unit,
                              unit == 2 ? (uint32_t)input[i] << 8 | input[i + 1] : input[i]);
            i += unit;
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

static void reset_sprite_video(SaturnMachine *machine)
{
    SaturnVdp1 *video = &machine->vdp1;
    SaturnProfiler *profile = video->profile;
    SaturnAddedDrawing *added = video->added;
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
    video->added = added;
    saturn_machine_add_drawing(machine, NULL, 0, 0, 0);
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

static Sh2BusResult write_data(void *user, uint32_t address, unsigned size, uint32_t value)
{
    return write_data_from(user, SATURN_WRITER_MASTER, address, size, value);
}

static bool scu_dma_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    SaturnMachine *machine = ((SaturnCpu *)user)->machine;
    const bool nested = machine->scu_dma_access;
    machine->scu_dma_access = true;
    const bool ok = read(user, address | 0x20000000, size, false, true, value) == SH2_BUS_OK;
    machine->scu_dma_access = nested;
    return ok;
}

static bool scu_dma_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    if (address >= 0x05fe0000 && address < 0x06000000)
        return false; /* The DMA destination cannot be the SCU's own registers. */
    SaturnMachine *machine = ((SaturnCpu *)user)->machine;
    const bool nested = machine->scu_dma_access;
    machine->scu_dma_access = true;
    const bool ok = write_data_from(user, SATURN_WRITER_SCU_DMA, address | 0x20000000, size, value) == SH2_BUS_OK;
    machine->scu_dma_access = nested;
    return ok;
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

#ifdef SATURNLLR_FUNCTION_CPU
/* Attribute at episode boundaries; the interpreter's own step stays unchanged. */
static void count_episode(const SaturnCpu *cpu, SaturnCpuStats *stats)
{
    if (!cpu->interpreter_fallback)
        return;
    const uint64_t steps = cpu->stats.interpreted_steps - cpu->episode_start;
    stats->interpreted_by_reason[cpu->episode_reason] += steps;
    stats->interpreted_by_origin[cpu->episode_origin] += steps;
}

/* Give the interpreted instructions since the last arrival to its row. */
static void settle_arrival(SaturnCpu *cpu)
{
    if (cpu->miss_row)
        cpu->machine->misses.rows[cpu->miss_row - 1].instructions += cpu->stats.interpreted_steps - cpu->miss_start;
    cpu->miss_start = cpu->stats.interpreted_steps;
}
#endif

#ifdef SATURNLLR_FUNCTION_CPU
static Sh2BusResult interpreted_read(void *user, uint32_t address, unsigned size, uint32_t *value);
static Sh2BusResult interpreted_write(void *user, uint32_t address, unsigned size, uint32_t value);
static Sh2BusResult interpreted_fetch(void *user, uint32_t address, uint16_t *word);
#endif

static void reset_cpu(SaturnCpu *cpu, bool slave, uint64_t clocks)
{
#ifdef SATURNLLR_FUNCTION_CPU
    count_episode(cpu, &cpu->stats);
    settle_arrival(cpu);
    cpu->miss_row = 0;
    cpu->interrupted = false;
    cpu->caller_interpreted = cpu->miss_returned = false;
    park_fiber(cpu);
    cpu->function = (Sh2FunctionContext){0};
    cpu->result = SH2_STEP_OK;
    cpu->dispatch_resume = false;
    cpu->interpreter_fallback = false;
    cpu->stats.in_fallback = false;
    cpu->module = SATURN_NO_FUNCTION_MODULE;
    cpu->module_tail = false;
    cpu->parked = cpu->miss_stop = false;
    cpu->entry_steps = UINT64_MAX;
    memset(cpu->copies, 0, sizeof(cpu->copies));
    static const Sh2Bus bus = {interpreted_read, interpreted_write, interpreted_fetch};
#else
    static const Sh2Bus bus = {read_data, write_data, fetch_word};
#endif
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
    saturn_execution_reset(machine->execution);
    memset(machine->low_ram, 0, sizeof(machine->low_ram));
    memset(machine->high_ram, 0, sizeof(machine->high_ram));
    if (machine->title_ram)
        memset(machine->title_ram, 0, SATURN_TITLE_RAM_SIZE);
    machine->title_speed = machine->speed = machine->next_speed = 1;
#ifdef SATURNLLR_FUNCTION_CPU
    for (unsigned i = 0; i < 2; ++i)
        destroy_fibers(&machine->cpu[i]);
    saturn_function_images_power_on(&machine->functions);
    saturn_native_misses_clear(&machine->misses);
    memcpy(machine->latched_pads, machine->pads, sizeof(machine->pads));
    machine->event_clock = 0;
    machine->event_pending = true;
#endif
    memset(machine->cpu, 0, sizeof(machine->cpu));
    machine->backup_writes = 0;
#ifdef SATURNLLR_DIRECT_BOOT
    machine->application_ended = false;
#endif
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
    reset_sprite_video(machine);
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

/* Whether the master entered the CD player, which ends the application. */
static bool starts_cd_player(SaturnMachine *machine, unsigned index, uint32_t pc)
{
#ifdef SATURNLLR_DIRECT_BOOT
    if (index != SATURN_MASTER || pc != SATURN_CD_PLAYER_ENTRY)
        return false;
    machine->application_ended = true;
    return true;
#else
    (void)machine;(void)index;(void)pc;
    return false;
#endif
}

static void choose_wide_scene(SaturnMachine *machine);
static void widen_step(SaturnMachine *machine, Sh2State *state, uint32_t pc, uint32_t word);

/* A watchdog that has run out resets the SH-2. */
static Sh2StepResult expire_watchdog(SaturnCpu *cpu)
{
    Sh2Context *context = &cpu->context;
    SaturnMachine *machine = cpu->machine;
    const Sh7604WatchdogEvent event = sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
    if (event == SH7604_WATCHDOG_NONE)
        return SH2_STEP_OK;
    const uint8_t reset_status = cpu->system.watchdog_reset;
    reset_cpu(cpu, cpu == &machine->cpu[SATURN_SLAVE], cpu->stats.elapsed_clocks);
    cpu->system.watchdog_reset = reset_status;
    if (event != SH7604_WATCHDOG_MANUAL_RESET)
        return sh2_power_on(context);
    context->state.pc = saturn_read_be(machine->bios + 8, 4);
    context->state.r[15] = saturn_read_be(machine->bios + 12, 4);
    context->state.sr = 0xf0;
    return SH2_STEP_OK;
}

/* The highest request at this SH-2: 16 for an NMI, 0 for none. external_vector acknowledges one that is not internal. */
static unsigned requested_interrupt(SaturnCpu *cpu, bool sleeping, uint8_t *external_vector, uint8_t *vector, bool *internal)
{
    SaturnMachine *machine = cpu->machine;
    const bool master = cpu == &machine->cpu[SATURN_MASTER];
    unsigned priority;
    *external_vector = 0;
    if (master) {
#ifdef SATURNLLR_BOARD_DEADLINES
        priority = machine->master_irq_priority;
        *external_vector = machine->master_irq_vector;
#else
        priority = saturn_scu_interrupt(&machine->scu, external_vector);
#endif
    } else {
        priority = machine->vblank ? 6 : machine->vdp2.hblank ? 2 : 0;
        *external_vector = (uint8_t)(machine->vblank ? 0x43 : 0x41);
    }
    *vector = (cpu->system.interrupt_control & 1) ? *external_vector : (uint8_t)(0x40 + priority / 2);
    *internal = false;
    const unsigned watchdog_priority = (cpu->system.interrupt_priority_a >> 4) & 15;
    const bool dmac_first = ((cpu->system.interrupt_priority_a >> 8) & 15) == watchdog_priority && dmac_interrupt_vector(cpu);
    if ((cpu->system.watchdog_control & 0x80) && watchdog_priority > priority && !dmac_first) {
        priority = watchdog_priority;
        *vector = (uint8_t)(cpu->system.interrupt_vectors[4] >> 8);
        *internal = true;
    }
    priority = onchip_interrupt(cpu, priority, vector, internal);
    if (master && machine->master_nmi) {
        *vector = 11;
        *internal = true;
        return 16;
    }
    return sleeping && (cpu->system.standby_control & 0x80) ? 0 : priority;
}

/* One instruction outside compiled code. fetched: its word. */
static Sh2StepResult execute_instruction(SaturnMachine *machine, unsigned index, uint16_t *fetched)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2Context *context = &cpu->context;
    SaturnProfiler *profile = machine->profile;
    const uint64_t before = context->state.cycles;
    const uint32_t pc = context->state.pc;
    const SaturnPerfBucket code = index == SATURN_MASTER ? SATURN_PERF_MASTER : SATURN_PERF_SLAVE;
#ifdef SATURNLLR_SH2_INTERPRETER
    saturn_profile_bucket(profile, code);
    bool interpreted;
    const Sh2StepResult result = sh2_step_with_fallback(context, NULL, &interpreted);
    if (result == SH2_STEP_OK && machine->wide_title && cpu->fetched_pc == pc)
        widen_step(machine, &context->state, pc, cpu->fetched_word);
    *fetched = cpu->fetched_word;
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
    *fetched = word;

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
    if (result == SH2_STEP_OK && machine->wide_title)
        widen_step(machine, &context->state, pc, word);
#endif
    saturn_profile_bucket(profile, SATURN_PERF_SCHEDULER);
    const uint64_t retired = context->state.cycles - before;
    cpu->stats.elapsed_clocks += clocks_for(cpu, retired);
#ifdef SATURNLLR_FUNCTION_CPU
    /* Compiled code advances the refresh timer by nothing but bus waits either. */
    cpu->function.fuel = retired < cpu->function.fuel ? cpu->function.fuel - retired : 0;
#else
    sh7604_bsc_advance(&cpu->bsc, retired);
#endif
    return result;
}

#ifndef SATURNLLR_FUNCTION_CPU
static Sh2StepResult step_cpu(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2Context *context = &cpu->context;
    if (cpu->system.watchdog_deadline && cpu->stats.elapsed_clocks >= cpu->system.watchdog_deadline) {
        const Sh2StepResult result = expire_watchdog(cpu);
        if (result != SH2_STEP_OK)
            return result;
    }
    run_dmac(cpu);
    uint8_t external_vector, vector;
    bool internal_irq;
    const unsigned priority = requested_interrupt(cpu, context->state.sleeping, &external_vector, &vector, &internal_irq);
    const bool nmi = priority == 16;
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
        if ((cpu->system.standby_control & 0x80) && index == SATURN_MASTER && !machine->slave_running &&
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
    uint16_t word;
    return execute_instruction(machine, index, &word);
}
#endif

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
        reset_sprite_video(machine);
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
        if (machine->wide_title)
            choose_wide_scene(machine);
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
        machine->vdp1.wide_sprite_edges = machine->wide_scene && machine->wide_scene->sprite_edges &&
                                          saturn_machine_wide_margin(machine, &native_width);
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
    cpu->stats.elapsed_clocks += clocks_for(cpu, function->pending_cost);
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

static bool function_service(Sh2FunctionContext *function);
static bool function_memory(void *user, uint32_t address, unsigned size, bool write, uint32_t *value);
static bool function_idle_poll(Sh2FunctionContext *function, uint32_t address, unsigned size, uint32_t mask, bool wait_while_zero);
static Sh2Function resolve_function(void *user, uint32_t pc);
static void retire_function_loader(void *user, const Sh2FunctionCode *image, uint32_t source, uint32_t destination);
static bool restart_function_loader(void *user, const Sh2FunctionCode *image, uint32_t source, uint32_t destination);

/* The other way round. The rest of the slice stays. */
static void load_function(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    const Sh2State *state = &cpu->context.state;
    Sh2FunctionContext *function = &cpu->function;
    *function = (Sh2FunctionContext){
        .pc = state->pc, .sleeping = state->sleeping, .fuel = function->fuel,
        .registers = {.sr = state->sr, .gbr = state->gbr, .vbr = state->vbr, .pr = state->pr, .mach = state->mach, .macl = state->macl},
        .service = function_service, .memory = function_memory, .resolve = resolve_function,
        .tail_transfer = retire_function_loader, .restart_transfer = restart_function_loader,
        .idle_poll = function_idle_poll, .user = cpu,
        .mapped = {
            {EXTERNAL_MIRRORS, 0x06000000, 0x02000000, WORK_RAM_SIZE - 1, machine->high_ram, machine->high_ram, machine->functions.wram[1]},
            {EXTERNAL_MIRRORS, 0x00200000, 0x00200000, WORK_RAM_SIZE - 1, machine->low_ram, machine->low_ram, machine->functions.wram[0]},
            third_area(machine)
        }
    };
    memcpy(function->registers.r, state->r, sizeof(state->r));
}

static bool bound_function_pc(SaturnCpu *cpu, uint32_t pc, bool *mismatch)
{
    SaturnMachine *machine = cpu->machine;
    size_t module;
    return saturn_function_images_bind(&machine->functions, pc, machine->bios,
                                       machine->low_ram, machine->high_ram, &module, mismatch) != NULL;
}

static bool module_current(SaturnCpu *cpu, size_t module)
{
    SaturnMachine *machine = cpu->machine;
    return saturn_function_images_current(&machine->functions, module, machine->bios,
                                          machine->low_ram, machine->high_ram);
}

/* The native code this CPU needs next no longer matches guest memory, so abandon
   the fiber for the counted interpreter, which resumes from architectural state. */
static Sh2StepResult code_write_miss(SaturnCpu *cpu, size_t module)
{
    cpu->miss_reason = SATURN_MISS_CODE_WRITE;
    cpu->miss_module = module;
    return SH2_STEP_NATIVE_MISS;
}

static void clear_function_execution(SaturnCpu *cpu)
{
    if (cpu->interpreter_fallback) {
        count_episode(cpu, &cpu->stats);
        settle_arrival(cpu);
        cpu->miss_row = 0;
        cpu->caller_interpreted = true;
        cpu->caller_origin = cpu->episode_origin;
    }
    park_fiber(cpu);
    load_function(cpu);
    cpu->result = SH2_STEP_OK;
    cpu->dispatch_resume = false;
    cpu->interpreter_fallback = false;
    cpu->stats.in_fallback = false;
    cpu->module = SATURN_NO_FUNCTION_MODULE;
    cpu->module_tail = false;
}

static SaturnMissedEntry transfer_entry(uint16_t word)
{
    if ((word & 0xf0ff) == 0x400b || (word & 0xf0ff) == 0x0003 || (word & 0xf000) == 0xb000)
        return SATURN_ENTRY_CALL;
    if ((word & 0xf0ff) == 0x402b || (word & 0xf0ff) == 0x0023)
        return SATURN_ENTRY_JUMP;
    return word == 0x000b ? SATURN_ENTRY_RETURN : word == 0x002b ? SATURN_ENTRY_RESUME : SATURN_ENTRY_LOOP;
}

/* The two SH-2s take turns. A turn ends, and an interrupt starts, at the first stop after the slice is used up: where a call arrives, or a
   branch or jump that does not go forward. That depends on the program alone. Compiled and interpreted code keep to the same stops and
   the same clocks, so a title runs the same however much of it is compiled. */
static bool is_stop(SaturnMissedEntry entry, uint32_t source, uint32_t target)
{
    return entry == SATURN_ENTRY_CALL || ((entry == SATURN_ENTRY_JUMP || entry == SATURN_ENTRY_LOOP) &&
           (target & ~EXTERNAL_MIRRORS) <= (source & ~EXTERNAL_MIRRORS));
}

/* A return is no stop. But code that goes round by returns alone must not keep the machine to itself. */
static bool overdue(const SaturnCpu *cpu)
{
    enum { MOST = 1 << 16 }; /* Clocks. No console code goes on for that long without a call or a loop. */
    return cpu->stats.elapsed_clocks - cpu->slice_clock > MOST;
}

/* A slice of native code runs to the event known when it began. A command given to a device in the middle may make a nearer one: the slice
   then ends there, at the next safepoint, as the instruction-by-instruction machine would see it. PowerSlave asks the CD block thousands of
   small questions and waits for each answer: told only at the end of the slice, its loading took several times as long. */
static void end_slice_at_new_event(SaturnCpu *cpu, uint32_t physical)
{
    const uint32_t page = physical >> 16;
    if (page != 0x0589 && page != 0x05d0 && page != 0x05fe && (physical < 0x00100000 || physical >= 0x00180000))
        return;
    SaturnMachine *machine = cpu->machine;
    const uint64_t now = cpu->stats.elapsed_clocks, deadline = board_deadline(machine, machine->event_clock);
    const uint64_t left = (deadline > now ? deadline - now : 0) * machine->speed; /* Fuel counts the SH-2's own clocks. */
    if (left < cpu->function.fuel)
        cpu->function.fuel = left;
}

/* What runs at its own pace catches up with an access outside work RAM. */
static bool reach_device(SaturnCpu *cpu, uint32_t physical)
{
    SaturnMachine *machine = cpu->machine;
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
    return true;
}

/* What a store outside plain work RAM sets off at once. */
static void follow_store(SaturnCpu *cpu, uint32_t address)
{
    SaturnMachine *machine = cpu->machine;
    const uint32_t physical = address & ~EXTERNAL_MIRRORS;
    end_slice_at_new_event(cpu, physical);
    /* The SH-2's own transfer runs when this CPU is next serviced. A program that starts one and polls its end flag
       would otherwise spin through the rest of the slice, up to 32 sound samples. */
    if (address >= UINT32_C(0xffffff80) && sh7604_dmac_next(&cpu->dmac, 0) != SH7604_DMAC_NONE)
        cpu->function.fuel = 0;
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
}

#ifndef SATURNLLR_STOP_ON_MISS
static void record_arrival(SaturnCpu *cpu, uint32_t target, uint32_t source, SaturnNativeMissReason reason,
                           SaturnMissedEntry entry, bool interpreted, bool compiled)
{
    SaturnMachine *machine = cpu->machine;
    const SaturnNativeMiss arrival = {
        .target_pc = target, .source_pc = source, .reason = reason, .entry = entry,
        .cpu = cpu == &machine->cpu[SATURN_SLAVE], .interpreted = interpreted, .compiled = compiled,
        .first_field = machine->frames, .last_field = machine->frames
    };
    uint32_t physical;
    const uint8_t *code = NULL;
    if (external_address(target, &physical) && (target & 0xffff) <= 0x10000 - sizeof(arrival.code)) {
        code = rom_address(machine, physical);
        if (!code)
            code = work_ram(machine, physical);
    }
    settle_arrival(cpu);
    cpu->miss_row = saturn_native_misses_add(&machine->misses, &arrival, code) + 1;
}

/* The interpreter arrived at an address without native code by itself. Note the function or the handler
   it entered. Of the other arrivals, only those inside native code tell of an entry it lacks. */
static void note_interpreted_arrival(SaturnCpu *cpu, uint32_t target, uint32_t source, bool interrupt, bool mismatch)
{
    SaturnMachine *machine = cpu->machine;
    uint16_t word;
    if (!interrupt && !saturn_machine_fetch_word(machine, source, &word))
        return;
    const SaturnMissedEntry entry = interrupt ? SATURN_ENTRY_INTERRUPT : transfer_entry(word);
    const bool compiled = saturn_function_images_compiled(&machine->functions, target);
    if (entry == SATURN_ENTRY_RESUME || (entry == SATURN_ENTRY_RETURN && !compiled) ||
        (entry == SATURN_ENTRY_LOOP && (!compiled || target > source)))
        return;
    record_arrival(cpu, target, interrupt ? target : source, mismatch ? SATURN_MISS_MODULE_MISMATCH : SATURN_MISS_NO_ENTRY,
                   entry, true, compiled);
}

static void use_function_fallback(SaturnCpu *cpu, uint32_t pc,
                                  SaturnNativeMissReason reason, uint32_t source)
{
    const bool returned = cpu->miss_returned && cpu->caller_interpreted && reason == SATURN_MISS_NO_ENTRY;
    cpu->miss_returned = false;
    cpu->parked = cpu->miss_stop && !cpu->function.fuel;
    cpu->miss_stop = false;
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
    bool mismatch;
    /* All SH2_UNBOUND forms publish registers after the transfer's slot.
       Entry lookup misses also precede their target's first instruction.
       Memory and unimplemented faults must execute their faulting instruction. */
    const bool target_state = cpu->function.has_unbound_target || reason == SATURN_MISS_NO_ENTRY ||
                              reason == SATURN_MISS_MODULE_MISMATCH;
    if (target_state && reason != SATURN_MISS_CODE_WRITE && reason != SATURN_MISS_SOUND_CPU &&
        reason != SATURN_MISS_UNIMPLEMENTED && !cpu->context.state.delay_pending && bound_function_pc(cpu, pc, &mismatch)) {
        clear_function_execution(cpu);
        ++stats->native_rebounds;
        return;
    }
    const bool transfer = reason != SATURN_MISS_CODE_WRITE && reason != SATURN_MISS_UNIMPLEMENTED && reason != SATURN_MISS_SOUND_CPU;
    record_arrival(cpu, pc, source, reason, transfer ? cpu->miss_entry : SATURN_ENTRY_RESUME, false,
                   saturn_function_images_compiled(&cpu->machine->functions, pc));
    if (reason == SATURN_MISS_CODE_WRITE)
        ++cpu->machine->functions.writes[cpu->miss_module].dropped;
    cpu->episode_start = stats->interpreted_steps;
    cpu->episode_reason = reason;
    cpu->episode_origin = returned ? cpu->caller_origin : reason;
    ++stats->fallback_episodes;
    stats->in_fallback = true;
    if (stats->fallback_episodes <= 8)
        fprintf(stderr,"native_fallback processor=%s pc=%08x reason=%u field=%llu\n",
            cpu==&cpu->machine->cpu[SATURN_MASTER] ? "master-sh2" : "slave-sh2",
            pc, (unsigned)reason, (unsigned long long)cpu->machine->frames);
    cpu->interpreter_fallback = true;
    load_function(cpu);
}

static Sh2BusResult interpreted_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    SaturnCpu *cpu = user;
    return sh2_function_mapped_read(&cpu->function, address, size, value) ? SH2_BUS_OK :
           reach_device(cpu, address & ~EXTERNAL_MIRRORS) ? read(cpu, address, size, false, false, value) : SH2_BUS_FAULT;
}

/* Like compiled code, the interpreter reads and writes work RAM itself, past the model of the cache. */
static Sh2BusResult interpreted_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    SaturnCpu *cpu = user;
    if (sh2_function_mapped_write(&cpu->function, address, size, value))
        return SH2_BUS_OK;
    if (!reach_device(cpu, address & ~EXTERNAL_MIRRORS))
        return SH2_BUS_FAULT;
    const Sh2BusResult result = write_data(cpu, address, size, value);
    if (result == SH2_BUS_OK)
        follow_store(cpu, address);
    return result;
}

static Sh2BusResult interpreted_fetch(void *user, uint32_t address, uint16_t *word)
{
    SaturnCpu *cpu = user;
    uint32_t value;
    const Sh2BusResult result = sh2_function_mapped_read(&cpu->function, address, 2, &value) ? SH2_BUS_OK :
                                read(cpu, address, 2, true, false, &value);
    *word = (uint16_t)value;
    return result;
}
#endif

static void unbound_function_miss(SaturnCpu *cpu)
{
    const uint32_t source = cpu->function.pc, target = cpu->function.unbound_target;
    uint16_t word = 0;
    saturn_machine_fetch_word(cpu->machine, source, &word);
    cpu->miss_entry = transfer_entry(word);
    cpu->miss_stop = is_stop(cpu->miss_entry, source, target);
    if (cpu->miss_reason == SATURN_MISS_MODULE_MISMATCH && cpu->miss_pc == target)
        return;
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
    const uint32_t physical = address & ~EXTERNAL_MIRRORS;
    if (!reach_device(cpu, physical))
        return false;
    if (!write) {
        const bool ok = read(cpu, address, size, false, false, value) == SH2_BUS_OK;
        if (ok && !module_current(cpu, cpu->module)) {
            cpu->result = code_write_miss(cpu, cpu->module);
            cpu->function.exit_after_instruction = true;
        }
        return ok;
    }
    cpu->native_store = true;
    uint32_t ram_address;
    uint8_t *bytes = external_address(address, &ram_address) ? work_ram(machine, ram_address) : NULL;
    if (bytes) {
        const unsigned bank = ram_address >= 0x06000000;
        const uint32_t offset = physical & (WORK_RAM_SIZE - 1);
        uint8_t input[4];
        saturn_write_be(input, size, *value);
        if (saturn_function_code_span(&machine->functions, bank, offset, size) &&
            saturn_function_images_breaks(&machine->functions, cpu->module, bank, offset, size, bytes - offset, input)) {
#ifdef SATURNLLR_STOP_ON_MISS
            const SaturnNativeWrite code_write = code_store(cpu, SATURN_WRITER_MASTER, address, size);
            store_code(machine, bank, offset, size, input, &code_write);
#endif
            /* The store changes the code it runs in. Defer all of it: the interpreter
               performs and records it. Generated fault publication leaves register
               write-back and this instruction's retirement undone. */
            cpu->native_store = false;
            cpu->function.access_pc = 0;
            cpu->result = code_write_miss(cpu, cpu->module);
            return false;
        }
    }
    const Sh2BusResult stored = write_data(cpu, address, size, *value);
    cpu->native_store = false;
    cpu->function.access_pc = 0;
    if (stored != SH2_BUS_OK)
        return false;
    follow_store(cpu, address);
    if (!module_current(cpu, cpu->module)) {
        cpu->result = code_write_miss(cpu, cpu->module);
        cpu->function.exit_after_instruction = true;
    }
    return true;
}

/* A code-write miss at a transfer, before the instruction at the published PC. */
static Sh2StepResult code_write_transfer(SaturnCpu *cpu, size_t module)
{
    Sh2FunctionContext *function = &cpu->function;
    function->fault_delay_pending = false;
    function->exit_after_instruction = false;
    cpu->miss_pc = function->pc;
    return code_write_miss(cpu, module);
}

/* Every transfer between modules enters here, in place of the resolved function, so the
   engine knows which module is executing and can stop a return into changed code. Calls
   within a module stay direct and need no check: a write to the executing module leaves
   native code at the store or before the next safepoint resumes. */
static Sh2FunctionResult enter_function_module(Sh2FunctionContext *function)
{
    SaturnCpu *cpu = function->user;
    if (cpu->module_tail) {
        /* Let the jumping function leave the native stack before its target runs. */
        cpu->module_tail = false;
        function->next = enter_function_module;
        return SH2_FUNCTION_TAIL;
    }
    const size_t caller = cpu->module;
    Sh2FunctionResult result = SH2_FUNCTION_TAIL;
    function->next = enter_function_module;
    while (result == SH2_FUNCTION_TAIL) {
        if (function->next != enter_function_module) {
            result = function->next(function);
            continue;
        }
        cpu->module_tail = false;
        /* A loader handoff can release or rewrite the target after it resolved. */
        if (!module_current(cpu, cpu->resolved_module)) {
            cpu->result = code_write_transfer(cpu, cpu->resolved_module);
            cpu->miss_stop = true; /* Nearly always a call. */
            result = SH2_FUNCTION_EXIT;
            break;
        }
        cpu->module = cpu->resolved_module;
        result = cpu->resolved(function);
    }
    cpu->module = caller;
    /* A caller's frame continues only at an address of its own. */
    if (result == SH2_FUNCTION_RETURNED && saturn_function_images_contains(&cpu->machine->functions, caller, function->pc) &&
        !module_current(cpu, caller)) {
        cpu->result = code_write_transfer(cpu, caller);
        return SH2_FUNCTION_EXIT;
    }
    return result;
}

static Sh2Function resolve_function(void *user, uint32_t pc)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    bool mismatch;
    cpu->resolved = saturn_function_images_bind(&machine->functions, pc, machine->bios,
                                                machine->low_ram, machine->high_ram, &cpu->resolved_module, &mismatch);
    cpu->miss_pc = pc;
    cpu->miss_reason = mismatch ? SATURN_MISS_MODULE_MISMATCH : SATURN_MISS_NO_ENTRY;
    return cpu->resolved ? enter_function_module : NULL;
}

static void retire_function_loader(void *user, const Sh2FunctionCode *image, uint32_t source, uint32_t destination)
{
    SaturnCpu *cpu = user;
    cpu->module_tail = true;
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

/* Start the handler of the highest request that this SH-2 lets through. */
static Sh2StepResult accept_interrupt(SaturnCpu *cpu, bool *taken)
{
    SaturnMachine *machine = cpu->machine;
    Sh2FunctionContext *function = &cpu->function;
    Sh2FunctionRegisters *regs = &function->registers;
    uint8_t external_vector, vector;
    bool internal;
    unsigned priority = requested_interrupt(cpu, function->sleeping, &external_vector, &vector, &internal);
    *taken = priority > ((regs->sr >> 4) & 15);
    if (!*taken)
        return SH2_STEP_OK;
    if (priority == 16) {
        priority = 15;
        machine->master_nmi = false;
    } else if (cpu == &machine->cpu[SATURN_MASTER] && !internal) {
        saturn_scu_ack_interrupt(&machine->scu, external_vector);
    }

    uint32_t sr = regs->sr, pc = function->pc, handler_pc;
    if (!function_access(cpu, regs->r[15] - 4, true, &sr) ||
        !function_access(cpu, regs->r[15] - 8, true, &pc) ||
        !function_access(cpu, regs->vbr + 4 * vector, false, &handler_pc))
        return SH2_STEP_BUS_FAULT;
    regs->r[15] -= 8;
    regs->sr = (regs->sr & ~0xf0u) | (priority << 4);
    function->sleeping = false;
    ++cpu->stats.interrupts;
    function->pc = handler_pc;
    return SH2_STEP_OK;
}

static Sh2StepResult function_interrupt(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    Sh2FunctionContext *function = &cpu->function;
    const uint32_t resume = function->pc;
    bool taken;
    const Sh2StepResult accepted = accept_interrupt(cpu, &taken);
    if (accepted != SH2_STEP_OK || !taken)
        return accepted;
    const uint32_t handler_pc = function->pc;
    /* The later checks are not enough: a vector read over the bus may have recorded this miss already,
       and a native handler would run and then return that result under some other address. */
    if (!module_current(cpu, cpu->module))
        return code_write_transfer(cpu, cpu->module);
    const Sh2Function handler = resolve_function(cpu, handler_pc);
    if (!handler) {
        cpu->miss_entry = SATURN_ENTRY_INTERRUPT;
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
    fprintf(stderr, "Native SH-2 interrupt handler at %08x exited with status %u\n", (unsigned)handler_pc, (unsigned)result);
    return SH2_STEP_UNSUPPORTED;
}

static bool function_service(Sh2FunctionContext *function)
{
    SaturnCpu *cpu = function->user;
    if (cpu->entry_steps == cpu->stats.native_steps + function->pending_instructions)
        return true; /* It arrived by a return. The next stop hands over. */
    charge_function(cpu);
    publish_function(cpu, &cpu->context.state);
    do {
        saturn_function_fiber_yield(cpu->fiber);
        run_dmac(cpu);
        cpu->result = function_interrupt(cpu);
        /* Anything can have written while this CPU was parked: the other CPU, the
           board, a mod or its own transfer above. Only the code it resumes matters.
           A handler that switched threads leaves the parked function instead. */
        if (cpu->result == SH2_STEP_OK && !cpu->dispatch_resume && !module_current(cpu, cpu->module))
            cpu->result = code_write_transfer(cpu, cpu->module);
    } while (function->sleeping && cpu->result == SH2_STEP_OK && !cpu->dispatch_resume);
    return cpu->result == SH2_STEP_OK && !cpu->dispatch_resume;
}

static bool function_idle_poll(Sh2FunctionContext *function, uint32_t address, unsigned size, uint32_t mask,
                               bool wait_while_zero)
{
    SaturnCpu *cpu = function->user;
    SaturnMachine *machine = cpu->machine;
    uint32_t value, physical;
    charge_function(cpu);
    if (address == SH7604_FRT_BASE + 1 && size == 1 && mask == 0x80) {
        value = cpu->frt.status;
    } else if (!external_address(address, &physical) || (address & (size - 1))) {
        return false;
    } else if ((physical - 0x00200000 < 0x00200000) || physical >= 0x06000000) {
        value = saturn_read_be(work_ram(machine, physical), size);
    } else if (physical - 0x00100000 < 0x00080000 && (physical & 0x7f) == 0x63 && size == 1) {
        value = machine->smpc.busy;
    } else if (physical == 0x05f80004 && size == 2 && mask == 0x08) {
        if (!saturn_vdp2_read_at(&machine->vdp2, physical, size, cpu->stats.elapsed_clocks, &value))
            return false;
    } else {
        return false;
    }
    return ((value & mask) == 0) == wait_while_zero;
}

typedef enum { COPY_NONE, COPY_WAITS, COPY_DONE } CopyResult;

/* The whole byte copy at the PC: r6 bytes from r5 to r4. */
static CopyResult copy_bytes(SaturnCpu *cpu)
{
    SaturnMachine *machine = cpu->machine;
    Sh2FunctionContext *function = &cpu->function;
    Sh2FunctionRegisters *regs = &function->registers;
    uint32_t destination, source;
    if (!external_address(regs->r[4], &destination) || !external_address(regs->r[5], &source))
        return COPY_NONE;
    const unsigned bytes = regs->r[6];
    const uint8_t *from = work_ram(machine, source);
    if (!bytes || !from || bytes > WORK_RAM_SIZE - (source & (WORK_RAM_SIZE - 1)))
        return COPY_NONE;
    uint8_t *to = ram_copy_destination(machine, source, destination, bytes);
    if (!to)
        return COPY_NONE;

    enum { COPIES = sizeof(cpu->copies) / sizeof(*cpu->copies) };
    unsigned paid = 0;
    while (paid < COPIES && !(cpu->copies[paid].bytes == bytes && cpu->copies[paid].pc == function->pc &&
                              cpu->copies[paid].stack == regs->r[15] && cpu->copies[paid].to == regs->r[4] && cpu->copies[paid].from == regs->r[5]))
        ++paid;
    if (paid < COPIES) {
        cpu->copies[paid].bytes = 0;
    } else {
        const uint64_t cost = (uint64_t)bytes * 6 + 5;
        function->pending_cost += cost;
        function->pending_instructions += (uint64_t)bytes * 5 + 5;
        function->fuel = cost >= function->fuel ? 0 : function->fuel - cost;
        if (!function->fuel) {
            /* Deliver due board reads against the preceding complete RAM buffer.
               The lifted copy publishes its new contents together on return. */
            const unsigned next = cpu->next_copy++ % COPIES;
            cpu->copies[next].pc = function->pc;
            cpu->copies[next].stack = regs->r[15];
            cpu->copies[next].to = regs->r[4];
            cpu->copies[next].from = regs->r[5];
            cpu->copies[next].bytes = bytes;
            return COPY_WAITS;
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
    return COPY_DONE;
}

bool saturn_function_linear_copy(Sh2FunctionContext *function, Sh2FunctionResult *result)
{
    CopyResult copied;
    while ((copied = copy_bytes(function->user)) == COPY_WAITS) {
        if (!function_service(function)) {
            *result = SH2_FUNCTION_EXIT;
            return true;
        }
    }
    *result = SH2_FUNCTION_RETURNED;
    return copied == COPY_DONE;
}

static void run_function_cpu(void *user)
{
    SaturnCpu *cpu = user;
    Sh2FunctionContext *function = &cpu->function;
    bool returned = false, called = false;
    SaturnMissedEntry arrival = SATURN_ENTRY_START;
    for (;;) {
        const Sh2Function entry = resolve_function(cpu, function->pc);
        if (!entry) {
            /* A jump or call to missing code is unbound at its source, so an
               outer frame that returned here is returning to its caller. */
            cpu->miss_returned = returned;
            cpu->miss_stop = called || overdue(cpu);
            cpu->miss_entry = returned && cpu->interrupted && function->pc == cpu->interrupted_pc ? SATURN_ENTRY_RESUME : arrival;
            cpu->machine->fault = (SaturnBusFault){.address = function->pc, .instruction = true};
            cpu->result = SH2_STEP_NATIVE_MISS;
            break;
        }
        cpu->entry_steps = called || overdue(cpu) ? UINT64_MAX : cpu->stats.native_steps;
        const Sh2FunctionResult result = sh2_function_finish_tails(function, entry(function));
        charge_function(cpu);
        called = result == SH2_FUNCTION_RESTART && !cpu->dispatch_resume;
        returned = result == SH2_FUNCTION_RETURNED && !cpu->dispatch_resume;
        arrival = returned ? SATURN_ENTRY_RETURN : SATURN_ENTRY_RESUME;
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
    load_function(cpu);
    cpu->fiber = cpu->idle_fiber;
    cpu->idle_fiber = NULL;
    if (cpu->fiber && saturn_function_fiber_restart(cpu->fiber))
        return true;
    saturn_function_fiber_destroy(cpu->fiber);
    cpu->fiber = saturn_function_fiber_create(run_function_cpu, cpu);
    return cpu->fiber != NULL;
}

#ifndef SATURNLLR_STOP_ON_MISS
/* The bytes of code in the ROM or in work RAM, or NULL. */
static const uint8_t *code_at(const SaturnMachine *machine, uint32_t pc, uint32_t size)
{
    uint32_t physical;
    if (!external_address(pc, &physical))
        return NULL;
    const uint8_t *rom = rom_address(machine, physical);
    if (rom)
        return (physical & (SATURN_BIOS_SIZE - 1)) <= SATURN_BIOS_SIZE - size ? rom : NULL;
    return (physical & (WORK_RAM_SIZE - 1)) <= WORK_RAM_SIZE - size ? work_ram((SaturnMachine *)machine, physical) : NULL;
}

/* The interpreter's program goes on at state->pc after a transfer. True when it leaves the interpreter, for good or for the next slice. */
static bool arrive_interpreted(SaturnMachine *machine, unsigned index, uint32_t source, uint16_t word)
{
    SaturnCpu *cpu = &machine->cpu[index];
    const uint32_t pc = cpu->context.state.pc;
    if (starts_cd_player(machine, index, pc))
        return true;
    const SaturnMissedEntry entry = transfer_entry(word);
    const uint8_t *code = cpu->function.fuel && entry == SATURN_ENTRY_LOOP && source - pc <= 6 ? code_at(machine, pc, source - pc + 4) : NULL;
    Sh2IdlePoll poll;
    if (code && sh2_function_idle_poll(code, source - pc, &poll)) {
        if (function_idle_poll(&cpu->function, cpu->context.state.r[poll.address], poll.size, poll.mask, poll.wait_while_zero)) {
            cpu->stats.elapsed_clocks += clocks_for(cpu, cpu->function.fuel);
            cpu->function.fuel = 0;
        }
    }
    cpu->parked = !cpu->function.fuel && (is_stop(entry, source, pc) || overdue(cpu));
    bool mismatch;
    if (bound_function_pc(cpu, pc, &mismatch)) {
        clear_function_execution(cpu);
        cpu->interrupted = false;
        return true;
    }
    note_interpreted_arrival(cpu, pc, source, false, mismatch);
    return cpu->parked;
}

/* Interpret until the slice ends at a stop, compiled code can go on, or something fails. */
static Sh2StepResult interpret_function(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2State *state = &cpu->context.state;
    for (;;) {
        const uint32_t pc = state->pc;
        const bool slot = state->delay_pending;
        uint16_t word;
        const uint8_t *code = slot ? NULL : code_at(machine, pc, SH2_BYTE_COPY_BYTES);
        if (code && sh2_function_byte_copy(code)) {
            load_function(cpu);
            const CopyResult copied = copy_bytes(cpu);
            charge_function(cpu);
            publish_function(cpu, state);
            if (copied == COPY_WAITS) {
                cpu->parked = true;
                return SH2_STEP_OK;
            }
            if (copied == COPY_DONE) {
                if (arrive_interpreted(machine, index, pc + SH2_BYTE_COPY_BYTES - 4, 0x000b))
                    return SH2_STEP_OK;
                continue;
            }
        }
        cpu->result = SH2_STEP_OK;
        const Sh2StepResult result = execute_instruction(machine, index, &word);
        if (result != SH2_STEP_OK)
            return cpu->result != SH2_STEP_OK ? cpu->result : result;
        if (state->sleeping) {
            cpu->parked = true;
            return SH2_STEP_OK;
        }
        if (state->delay_pending || state->pc == pc + 2)
            continue;
        const uint32_t source = slot ? pc - 2 : pc;
        if (slot && !saturn_machine_fetch_word(machine, source, &word))
            word = 0;
        if (arrive_interpreted(machine, index, source, word))
            return SH2_STEP_OK;
    }
}

/* The next slice begins at the stop where the last one ended, outside compiled code: function_service for the interpreter. */
static Sh2StepResult resume_parked(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2State *state = &cpu->context.state;
    run_dmac(cpu);
    load_function(cpu);
    const uint32_t resume = state->pc;
    bool taken;
    cpu->context.interrupt_stage = 1; /* Its two stores belong to no instruction. */
    const Sh2StepResult result = accept_interrupt(cpu, &taken);
    cpu->context.interrupt_stage = 0;
    if (result != SH2_STEP_OK)
        return result;
    publish_function(cpu, state);
    cpu->parked = state->sleeping;
    if (!taken)
        return SH2_STEP_OK;
    saturn_execution_target(machine->execution, resume, state->pc, SATURN_EXEC_INTERRUPT, 0);
    cpu->interrupted = true;
    cpu->interrupted_pc = resume;
    bool mismatch;
    if (cpu->interpreter_fallback && !starts_cd_player(machine, index, state->pc)) {
        if (bound_function_pc(cpu, state->pc, &mismatch))
            clear_function_execution(cpu);
        else
            note_interpreted_arrival(cpu, state->pc, state->pc, true, mismatch);
    }
    return SH2_STEP_OK;
}
#endif

/* One turn of an SH-2. It changes between compiled and interpreted code as often as it has to, within the same slice. */
static Sh2StepResult run_slice(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
#ifndef SATURNLLR_STOP_ON_MISS
    if (cpu->parked) {
        const Sh2StepResult result = resume_parked(machine, index);
        if (result != SH2_STEP_OK || cpu->parked)
            return result;
    }
#endif
    for (;;) {
#ifndef SATURNLLR_STOP_ON_MISS
        if (cpu->interpreter_fallback) {
            const Sh2StepResult result = interpret_function(machine, index);
            if (result != SH2_STEP_OK || cpu->parked || saturn_machine_application_ended(machine))
                return result;
        }
#endif
        if ((!cpu->fiber && !start_function_cpu(cpu)) || !saturn_function_fiber_resume(cpu->fiber))
            return SH2_STEP_UNSUPPORTED;
        if (cpu->result != SH2_STEP_NATIVE_MISS)
            return cpu->result;
        if (starts_cd_player(machine, index, cpu->miss_pc))
            return SH2_STEP_OK;
#ifdef SATURNLLR_STOP_ON_MISS
        return SH2_STEP_NATIVE_MISS;
#else
        use_function_fallback(cpu, cpu->miss_pc, cpu->miss_reason, cpu->function.pc);
        if (cpu->parked)
            return SH2_STEP_OK;
#endif
    }
}

static Sh2StepResult step_function_machine(SaturnMachine *machine)
{
    if (saturn_machine_application_ended(machine))
        return SH2_STEP_OK;
    machine->speed = machine->next_speed;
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
        cpu->function.fuel = fuel * machine->speed;
        cpu->slice_clock = cpu->stats.elapsed_clocks;
        saturn_profile_bucket(profile, index == SATURN_MASTER ? SATURN_PERF_MASTER : SATURN_PERF_SLAVE);
        if (cpu->system.watchdog_deadline && cpu->stats.elapsed_clocks >= cpu->system.watchdog_deadline)
            result = expire_watchdog(cpu);
        const bool compiled = cpu->fiber && !cpu->interpreter_fallback;
        if (result != SH2_STEP_OK)
            ;
        else if ((compiled ? cpu->function.sleeping : cpu->context.state.sleeping) && !serviced)
            cpu->stats.elapsed_clocks += fuel;
        else
            result = run_slice(machine, index);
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
    if (saturn_machine_application_ended(machine))
        return SH2_STEP_OK;
    machine->speed = machine->next_speed;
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
    if (result == SH2_STEP_OK && !machine->cpu[index].context.state.delay_pending)
        starts_cd_player(machine, index, machine->cpu[index].context.state.pc);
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
    if (machine->frames != field) {
        finish_profile_field(machine);
#if SATURNLLR_DEBUG_RINGS
        saturn_code_images_field(&machine->execution->code, machine->frames);
#endif
    }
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
    } while (result == SH2_STEP_OK && current == machine->frames && !saturn_machine_application_ended(machine));
    saturn_function_scheduler_leave(attached);
#else
    do {
        result = saturn_machine_step(machine);
    } while (result == SH2_STEP_OK && current == machine->frames && !saturn_machine_application_ended(machine));
#endif
    return result;
}

bool saturn_machine_application_ended(const SaturnMachine *machine)
{
#ifdef SATURNLLR_DIRECT_BOOT
    return machine->application_ended;
#else
    (void)machine;
    return false;
#endif
}

uint64_t saturn_machine_backup_writes(const SaturnMachine *machine)
{
    return machine->backup_writes;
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

bool saturn_machine_record_code_window(SaturnMachine *machine, uint32_t base, size_t size)
{
#if SATURNLLR_DEBUG_RINGS && !defined(SATURNLLR_FUNCTION_CPU)
    return saturn_code_images_window(&machine->execution->code, base, size, machine->low_ram, machine->high_ram);
#else
    /* Function code stores to unguarded RAM without telling the machine. */
    (void)machine;(void)base;(void)size;
    return false;
#endif
}

bool saturn_machine_recorded_code(const SaturnMachine *machine, unsigned image, SaturnRecordedCode *out)
{
#if SATURNLLR_DEBUG_RINGS
    const SaturnCodeImages *code = &machine->execution->code;
    if (image >= code->image_count)
        return false;
    const SaturnCodeImage *row = code->images[image];
    *out = (SaturnRecordedCode){.window = row->window, .samples = row->samples, .first_field = row->first_field,
                                .last_field = row->last_field, .executed_words = row->executed_words,
                                .patched_words = row->patched_words};
    return true;
#else
    (void)machine;(void)image;(void)out;
    return false;
#endif
}

bool saturn_machine_code_record_complete(const SaturnMachine *machine, uint64_t *stale_fetches)
{
#if SATURNLLR_DEBUG_RINGS
    *stale_fetches = machine->execution->code.stale_fetches;
    return !machine->execution->code.failed;
#else
    (void)machine;
    *stale_fetches = 0;
    return false;
#endif
}

bool saturn_machine_write_recorded_code(const SaturnMachine *machine, unsigned image, FILE *bytes, FILE *map)
{
#if SATURNLLR_DEBUG_RINGS
    return image < machine->execution->code.image_count &&
           saturn_code_image_write(&machine->execution->code, image, bytes, map);
#else
    (void)machine;(void)image;(void)bytes;(void)map;
    return false;
#endif
}

unsigned saturn_machine_last_cpu(const SaturnMachine *machine)
{
    return machine->last_cpu;
}

#ifdef SATURNLLR_FUNCTION_CPU
const SaturnNativeMiss *saturn_machine_native_misses(SaturnMachine *machine, size_t *count, uint64_t *lost)
{
    for (unsigned i = 0; i < 2; ++i)
        settle_arrival(&machine->cpu[i]);
    *count = machine->misses.count;
    *lost = machine->misses.lost;
    return machine->misses.rows;
}

const SaturnNativeWrite *saturn_machine_native_writes(const SaturnMachine *machine, size_t *count)
{
    *count = machine->functions.count;
    return machine->functions.writes;
}

const SaturnCodeWrite *saturn_machine_code_writes(const SaturnMachine *machine, size_t *count, uint64_t *lost, uint64_t *quiet_lost)
{
    const SaturnCodeWrites *stores = machine->functions.stores;
    *count = stores ? stores->count : 0;
    *lost = stores ? stores->lost : 0;
    *quiet_lost = stores ? stores->quiet_lost : 0;
    return stores ? stores->rows : NULL;
}
#endif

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
#ifdef SATURNLLR_FUNCTION_CPU
    count_episode(&machine->cpu[cpu], &stats);
#endif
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

bool saturn_machine_sound_voice_miss(const SaturnMachine *machine, unsigned *slot)
{
    return saturn_scsp_voice_miss(&machine->sound, slot);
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

void saturn_machine_field_period(const SaturnMachine *machine, uint32_t *clocks, uint32_t *clock_hz)
{
    *clocks = saturn_vdp2_field_clocks(&machine->vdp2);
    *clock_hz = machine->smpc.clock_hz;
}

unsigned saturn_machine_wide_margin(const SaturnMachine *machine, unsigned *native_width)
{
    const bool wide_clock = (machine->vdp2.tvmd & 1) != 0;
    *native_width = wide_clock ? 352 : 320;
    if (machine->wide_title ? !machine->wide_scene || !machine->wide_scene->wide
                            : !(machine->vdp2.registers[0x020 / 2] & 0x10))
        return 0;
    return wide_clock ? machine->video_margin_352 : machine->video_margin_320;
}

void saturn_machine_set_wide_title(SaturnMachine *machine, const SaturnWideTitle *title)
{
    machine->wide_title = title;
    machine->wide_scene = NULL;
}

const char *saturn_machine_wide_scene(const SaturnMachine *machine)
{
    return machine->wide_scene ? machine->wide_scene->name : NULL;
}

unsigned saturn_machine_wide_side_layers(const SaturnMachine *machine, unsigned original)
{
    return machine->wide_scene ? machine->wide_scene->side_layers : original;
}

void saturn_machine_wide_report(const SaturnMachine *machine, SaturnWideReport *report)
{
    *report = machine->wide_report;
}

static bool wide_condition(const SaturnMachine *machine, const SaturnWideCondition *condition)
{
    const uint32_t physical = condition->address & UINT32_C(0x1fffffff);
    uint32_t value = 0;
    for (unsigned i = 0; i < condition->bytes; ++i) {
        const uint32_t at = physical + i;
        uint8_t byte;
        if (at >> 20 == 0x060)
            byte = machine->high_ram[at & (WORK_RAM_SIZE - 1)];
        else if (at >> 20 == 0x002)
            byte = machine->low_ram[at & (WORK_RAM_SIZE - 1)];
        else if (at >= UINT32_C(0x05f80000) && at < UINT32_C(0x05f80000) + sizeof(machine->vdp2.registers))
            byte = (uint8_t)(machine->vdp2.registers[(at & 0x1ff) / 2] >> (at & 1 ? 0 : 8));
        else
            return false;
        value = value << 8 | byte;
    }
    for (unsigned i = 0; i < condition->count; ++i)
        if ((value & condition->mask) == condition->values[i])
            return true;
    return false;
}

static void refuse_site(SaturnMachine *machine, const SaturnWideSite *site, uint32_t word)
{
    ++machine->wide_report.sites_refused;
    fprintf(stderr, "Widescreen site %08" PRIx32 " holds %04x instead of %04x and stays as it was\n",
            site->pc, (unsigned)word, (unsigned)site->word);
}

static bool wide_test(const SaturnWideSite *site, unsigned margin, uint32_t rn, uint32_t rm, bool original)
{
    const int64_t move = (int64_t)margin * site->side * site->units;
    if (!move)
        return original;
    int64_t a = (int32_t)rn, b = (int32_t)rm;
    if ((site->word & 0xf0ff) == 0x4011) /* CMP/PZ */
        return b >= move;
    if (site->kind == SATURN_WIDE_LIMIT_RM)
        b += move;
    else
        a += move;
    switch (site->word & 0xf00f) {
    case 0x3003: return a >= b; /* CMP/GE */
    case 0x3007: return a > b;  /* CMP/GT */
    default: return original;
    }
}

static int wide_anchor(SaturnMachine *machine, uint32_t key)
{
    for (unsigned i = 0; machine->wide_title && i < machine->wide_title->anchor_count; ++i)
        if (machine->wide_title->anchors[i].key == key)
            return machine->wide_title->anchors[i].side;
    SaturnWideReport *report = &machine->wide_report;
    for (unsigned i = 0; i < report->unknown_keys; ++i)
        if (report->keys[i] == key)
            return 0;
    if (report->unknown_keys < SATURN_WIDE_UNKNOWN_KEYS)
        report->keys[report->unknown_keys++] = key;
    return 0;
}

static void watch_room(SaturnMachine *machine, uint32_t pc, int32_t room)
{
    SaturnWideReport *report = &machine->wide_report;
    unsigned i = 0;
    while (i < report->rooms && report->room[i].pc != pc)
        ++i;
    if (i == SATURN_WIDE_ROOMS)
        return;
    if (i == report->rooms) {
        report->room[i].pc = pc;
        report->room[i].lowest = INT32_MAX;
        ++report->rooms;
    }
    if (room < report->room[i].lowest) {
        report->room[i].lowest = room;
        report->room[i].field = machine->frames;
    }
    report->room[i].dropped += room <= 0;
}

static uint32_t wide_reach(const SaturnMachine *machine, const SaturnWideSite *site, uint32_t original)
{
    const double wider = 1 + 2 * machine->video_margin_352 / 352.0;
    const int32_t reach = (int32_t)original < 0 ? (int32_t)(0 - original) : (int32_t)original;
    if (!machine->wide_title || !machine->video_margin_352 || reach >= site->units)
        return original;
    const uint32_t wanted = (uint32_t)(fmin(reach * wider * (1 + site->key_offset / 100.0), site->units) + 0.5);
    return (int32_t)original < 0 ? 0 - wanted : wanted;
}

static uint32_t wide_value(SaturnMachine *machine, const SaturnWideSite *site, unsigned native, unsigned margin,
                           uint32_t object, uint32_t original)
{
    if (site->kind == SATURN_WIDE_ROOM)
        watch_room(machine, site->pc, site->units
                   ? (site->units - (int32_t)(original & UINT32_C(0x1fffffff))) / site->key_offset : (int32_t)original);
    if (site->kind == SATURN_WIDE_CALL)
        return machine->wide_title && (unsigned)site->units < machine->wide_title->call_count
               ? machine->wide_title->calls[site->units](machine, margin, object, original) : original;
    if (site->kind == SATURN_WIDE_REACH)
        return wide_reach(machine, site, original);
    if (!margin)
        return original;
    const double wider = (double)(native + 2 * margin) / native, slope = site->units / 65536.0;
    switch (site->kind) {
    case SATURN_WIDE_SLOPE: return (uint32_t)(int32_t)((int32_t)original * (1 + (wider - 1) * (1 + site->key_offset / 100.0)));
    case SATURN_WIDE_RADIUS:
        return (uint32_t)(int32_t)((int32_t)original * sqrt((1 + slope * slope * wider * wider) / (1 + slope * slope)));
    case SATURN_WIDE_SIGNED: return (uint32_t)(int32_t)(int16_t)original;
    case SATURN_WIDE_POSITION: return original + (uint32_t)((int32_t)margin * site->side * site->units);
    case SATURN_WIDE_ANCHOR: {
        const uint32_t at = object + site->key_offset;
        const uint8_t *key = at & 3 ? NULL : work_ram(machine, at & UINT32_C(0x1fffffff));
        return key ? original + (uint32_t)((int32_t)margin * site->units * wide_anchor(machine, saturn_read_be(key, 4)))
                   : original;
    }
    default: return original;
    }
}

/* What the sites do in code that is not compiled: an instruction has just run at pc. All the values that a site can
 * change are in the register that bits 8 to 11 name, or in R0 after a load by GBR. */
static void widen_step(SaturnMachine *machine, Sh2State *state, uint32_t pc, uint32_t word)
{
    const SaturnWideTitle *title = machine->wide_title;
    const uint32_t physical = pc & UINT32_C(0x1fffffff);
    unsigned first = 0, end = title->site_count;
    if (!end || physical < title->sites[0].pc || physical > title->sites[end - 1].pc)
        return;
    while (first < end) {
        const unsigned middle = (first + end) / 2;
        if (title->sites[middle].pc < physical)
            first = middle + 1;
        else
            end = middle;
    }
    const unsigned wanted = first;
    if (wanted == title->site_count || title->sites[wanted].pc != physical)
        return;
    while (first < title->site_count && title->sites[first].pc == physical && title->sites[first].word != word)
        ++first; /* Programs can share an address. */
    if (first == title->site_count || title->sites[first].pc != physical) {
        if (!title->sites[wanted].live && !machine->wide_seen[wanted]) {
            machine->wide_seen[wanted] = 2;
            refuse_site(machine, &title->sites[wanted], word);
        }
        return;
    }
    const SaturnWideSite *site = &title->sites[first];
    if (machine->wide_seen[first] != 1) {
        machine->wide_seen[first] = 1;
        ++machine->wide_report.sites_interpreted;
    }
    unsigned native;
    const unsigned margin = saturn_machine_wide_margin(machine, &native);
    if (site->kind == SATURN_WIDE_LIMIT_RM || site->kind == SATURN_WIDE_LIMIT_RN) {
        state->sr = (state->sr & ~UINT32_C(1)) | wide_test(site, margin, state->r[word >> 8 & 15],
                                                                state->r[(word & 0xf0ff) == 0x4011 ? word >> 8 & 15 : word >> 4 & 15],
                                                                state->sr & 1);
    } else {
        uint32_t *result = &state->r[word >> 12 == 12 ? 0 : word >> 8 & 15];
        *result = wide_value(machine, site, native, margin, state->r[site->key_register & 15], *result);
    }
}

static void choose_wide_scene(SaturnMachine *machine)
{
    machine->wide_scene = NULL;
    for (unsigned i = 0; machine->wide_title && !machine->wide_scene && i < machine->wide_title->scene_count; ++i) {
        const SaturnWideScene *scene = &machine->wide_title->scenes[i];
        unsigned met = 0;
        while (met < scene->condition_count && wide_condition(machine, &scene->conditions[met]))
            ++met;
        if (met == scene->condition_count)
            machine->wide_scene = scene;
    }
    unsigned native;
    machine->next_speed = saturn_machine_wide_margin(machine, &native) ? machine->title_speed : 1;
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

/* The margin for a site, once its instruction is the one the title names. Native code runs only while all other
 * words are as compiled, so one look is enough except where the title declares a word the game patches. */
static unsigned site_margin(const Sh2FunctionContext *context, SaturnWideSite *site, unsigned *native)
{
    if (!site->state || site->live) {
        SaturnMachine *machine = ((const SaturnCpu *)context->user)->machine;
        uint32_t word = 0;
        const bool expected = sh2_function_mapped_read(context, site->pc, 2, &word) && word == site->word;
        if (site->state) { /* The game's own patches are no surprise. */
            site->state = expected ? 1 : 2;
            return expected ? saturn_machine_wide_margin(machine, native) : 0;
        }
        site->state = expected ? 1 : 2;
        if (expected)
            ++machine->wide_report.sites_reached;
        else
            refuse_site(machine, site, word);
    }
    return site->state == 1 ? saturn_machine_wide_margin(((const SaturnCpu *)context->user)->machine, native) : 0;
}

bool saturn_wide_test(const Sh2FunctionContext *context, SaturnWideSite *site, uint32_t rn, uint32_t rm, bool original)
{
    unsigned native;
    return wide_test(site, site_margin(context, site, &native), rn, rm, original);
}

uint32_t saturn_wide_value(const Sh2FunctionContext *context, SaturnWideSite *site, uint32_t object, uint32_t original)
{
    unsigned native = 0;
    const unsigned margin = site_margin(context, site, &native);
    return site->state == 1 ? wide_value(((const SaturnCpu *)context->user)->machine, site, native, margin, object, original)
                            : original;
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
