#include "saturnllr/machine.h"
#include "clock.h"
#include "cd_block.h"
#include "memory.h"
#include "scsp.h"
#include "scu.h"
#include "smpc.h"
#include "vdp1.h"
#include "vdp2.h"
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
#include "native_dispatch.h"
#endif

#include "sh2_recomp/sh7604_bsc.h"
#include "sh2_recomp/sh7604_cache.h"
#include "sh2_recomp/sh7604_divu.h"
#include "sh2_recomp/sh7604_dmac.h"
#include "sh2_recomp/sh7604_frt.h"
#if defined(SATURNLLR_SH2_INTERPRETER) || defined(SATURNLLR_SH2_DIAGNOSTIC_FALLBACK)
#include "sh2_recomp/interpreter.h"
#endif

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
} SaturnCpu;

struct SaturnMachine {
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
    const M68kStepModule *sound_program;
    const M68kStepModule *const *additional_sound_programs;
    size_t additional_sound_program_count;
    const SaturnScspDspCatalog *dsp_catalog;
    const SaturnScuDspCatalog *scu_dsp_catalog;
    uint8_t low_ram[WORK_RAM_SIZE];
    uint8_t high_ram[WORK_RAM_SIZE];
    uint8_t backup[SATURN_BACKUP_RAM_SIZE];
    uint16_t sdram_mode;
    SaturnScu scu;
    SaturnSmpc smpc;
    SaturnDigitalPad pads[2];
    SaturnVdp1 vdp1;
    SaturnVdp2 vdp2;
    SaturnDiscSource disc;
    SaturnCdBlock cd;
    SaturnCdCommandSink cd_command_sink;
    void *cd_command_user;
    SaturnScsp sound;
    SaturnAudioSink audio_sink;
    void *audio_user;
    bool sound_irq_line, slave_running, vblank, master_nmi;
    unsigned video_target_width, video_target_height;
    unsigned video_margin_320, video_margin_352;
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

static Sh2BusResult read(SaturnCpu *cpu, uint32_t address, unsigned size, bool instruction,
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
        if (!instruction && (saturn_smpc_read(&machine->smpc, physical, size, value) ||
                             saturn_cd_read(&machine->cd, physical, size, value) ||
                             saturn_scsp_read(&machine->sound, physical, size, value) ||
                             saturn_vdp1_read(&machine->vdp1, physical, size, value) ||
                             saturn_vdp2_read(&machine->vdp2, physical, size, value) ||
                             saturn_scu_read(&machine->scu, physical, size, value)))
            return SH2_BUS_OK;
    } else if (sh7604_cache_array_read(&cpu->cache, address, size, value)) {
        return SH2_BUS_OK;
    } else if (!instruction) {
        unsigned wait = 0;
        if (address - SH7604_WATCHDOG_CONTROL < 16) {
            sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
            if (sh7604_system_read_watchdog(&cpu->system, address, size, value))
                return SH2_BUS_OK;
        }
        if (address >= SH7604_SERIAL_MODE && address <= SH7604_SERIAL_RX)
            sh7604_system_advance_serial(&cpu->system, cpu->stats.elapsed_clocks);
        if (sh7604_cache_address_read(&cpu->cache, &cpu->system, address, size, value) ||
            sh7604_bsc_read(&cpu->bsc, address, size, value) ||
            sh7604_system_read(&cpu->system, address, size, value) ||
            sh7604_frt_read(&cpu->frt, address, size, cpu->stats.elapsed_clocks, value) ||
            sh7604_dmac_read(&cpu->dmac, address, size, value) ||
            sh7604_divu_read(&cpu->divu, address, size, cpu->stats.elapsed_clocks, value, &wait)) {
            cpu->stats.elapsed_clocks += wait;
            sh7604_bsc_advance(&cpu->bsc, wait);
            return SH2_BUS_OK;
        }
    }
    return fault(cpu, address, size, 0, false, instruction);
}

static Sh2BusResult read_data(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    return read(user, address, size, false, value);
}

static Sh2BusResult fetch_word(void *user, uint32_t address, uint16_t *word)
{
    uint32_t value;
    Sh2BusResult result = read(user, address, 2, true, &value);
    if (result == SH2_BUS_OK)
        *word = (uint16_t)value;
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

static Sh2BusResult write_data(void *user, uint32_t address, unsigned size, uint32_t value)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    uint32_t physical;
    if (external_address(address, &physical)) {
        uint8_t *bytes = work_ram(machine, physical);
        if (bytes) {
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
                if (lane & 1)
                    machine->backup[(lane >> 1) & (SATURN_BACKUP_RAM_SIZE - 1)] = (uint8_t)value;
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
        if (saturn_smpc_write(&machine->smpc, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_cd_write(&machine->cd, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_scsp_write(&machine->sound, physical, size, value) ||
            saturn_vdp1_write(&machine->vdp1, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_vdp2_write(&machine->vdp2, physical, size, value) ||
            saturn_scu_write(&machine->scu, physical, size, value)) {
#ifdef SATURNLLR_BOARD_DEADLINES
            machine->board_deadline = 0;
#endif
            return SH2_BUS_OK;
        }
    } else {
        unsigned wait = 0;
        if (address - SH7604_WATCHDOG_CONTROL < 16) {
            sh7604_system_advance_watchdog(&cpu->system, cpu->stats.elapsed_clocks);
            if (sh7604_system_write_watchdog(&cpu->system, address, size, value))
                return SH2_BUS_OK;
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
            return SH2_BUS_OK;
        }
        const Sh7604SystemWrite system = sh7604_system_write(&cpu->system, address, size, value);
        if (system == SH7604_SYSTEM_CACHE_PURGE)
            sh7604_cache_purge(&cpu->cache);
        if (system != SH7604_SYSTEM_UNMAPPED)
            return SH2_BUS_OK;
        uint16_t mode;
        if (sh7604_sdram_mode_write(address, size, &mode)) {
            machine->sdram_mode = mode;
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
#ifdef SATURNLLR_INDEXED_NATIVE_DISPATCH
        machine->native_dispatch = saturn_native_dispatch_create(firmware, copies, copy_count, NULL, 0);
        if (!machine->native_dispatch) {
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
    if (machine)
        free(machine->vdp1.wide_frames);
    free(machine);
}

#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
void saturn_machine_set_sh2_miss_sink(SaturnMachine *machine, SaturnSh2MissSink sink, void *user)
{
    machine->miss_sink = sink;
    machine->miss_user = user;
}
#endif

static void reset_sprite_video(SaturnVdp1 *video)
{
    uint8_t *wide_frames = video->wide_frames;
    const bool wide_timing = video->wide_timing;
    saturn_vdp1_power_on(video);
    video->wide_frames = wide_frames;
    video->wide_timing = wide_timing;
    if (wide_frames)
        memset(wide_frames, 0, 2 * SATURN_VDP1_WIDE_FRAME_SIZE);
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
    return read(user, address | 0x20000000, size, false, value) == SH2_BUS_OK;
}

static bool scu_dma_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    if (address >= 0x05fe0000 && address < 0x06000000)
        return false; /* The DMA destination cannot be the SCU's own registers. */
    return write_data(user, address | 0x20000000, size, value) == SH2_BUS_OK;
}

static void reset_cpu(SaturnCpu *cpu, bool slave, uint64_t clocks)
{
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
    memset(machine->low_ram, 0, sizeof(machine->low_ram));
    memset(machine->high_ram, 0, sizeof(machine->high_ram));
    memset(machine->cpu, 0, sizeof(machine->cpu));
    machine->sdram_mode = 0;
    saturn_scu_power_on(&machine->scu);
    machine->scu.dsp.catalog = machine->scu_dsp_catalog;
    machine->scu_dsp_status = SATURN_SCU_DSP_OK;
    saturn_scsp_power_on(&machine->sound, machine->sound_program);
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
    machine->cd.command_sink = machine->cd_command_sink;
    machine->cd.command_user = machine->cd_command_user;
    saturn_smpc_power_on(&machine->smpc);
    reset_sprite_video(&machine->vdp1);
    saturn_vdp2_power_on(&machine->vdp2);
    machine->fault = (SaturnBusFault){0};
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &machine->cpu[i];
        cpu->machine = machine;
        reset_cpu(cpu, i == SATURN_SLAVE, 0);
    }
    /* SMPC holds the slave in reset at power-on. */
    return sh2_power_on(&machine->cpu[SATURN_MASTER].context);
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

static Sh2StepResult step_cpu(SaturnMachine *machine, unsigned index)
{
    SaturnCpu *cpu = &machine->cpu[index];
    Sh2Context *context = &cpu->context;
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
        const Sh2StepResult irq = sh2_interrupt(context, priority, vector);
        if (irq != SH2_STEP_OK)
            return irq;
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
#ifdef SATURNLLR_SH2_INTERPRETER
    bool interpreted;
    const Sh2StepResult result = sh2_step_with_fallback(context, NULL, &interpreted);
    if (result == SH2_STEP_OK && interpreted)
        ++cpu->stats.interpreted_steps;
#else
    uint16_t word;
    Sh2StepResult result = sh2_fetch16(context, &word);
    if (result != SH2_STEP_OK)
        return result;

    /* Bind each boot ROM alias to the same catalog while leaving the
       architectural PC intact for branches and PC-relative loads. */
    uint32_t physical;
    if (!external_address(context->state.pc, &physical))
        return SH2_STEP_NATIVE_MISS;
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
        result = execute(context);
        if (result == SH2_STEP_OK) {
            ++cpu->stats.native_steps;
            cpu->stats.native_work_ram_steps += in_work_ram;
        }
    } else {
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
        if (machine->miss_sink && (in_work_ram || rom_address(machine, physical))) {
            machine->miss_sink(machine->miss_user, index, machine->frames, physical, word);
            bool interpreted;
            result = sh2_step_with_fallback(context, NULL, &interpreted);
            if (result == SH2_STEP_OK && interpreted)
                ++cpu->stats.interpreted_steps;
        } else
#endif
        {
            return SH2_STEP_NATIVE_MISS;
        }
    }
#endif
    const uint64_t retired = context->state.cycles - before;
    cpu->stats.elapsed_clocks += retired;
    sh7604_bsc_advance(&cpu->bsc, retired);
    return result;
}

static Sh2StepResult advance_board(SaturnMachine *machine, uint64_t clocks, Sh2StepResult result)
{
    SaturnCpu *master = &machine->cpu[SATURN_MASTER], *slave = &machine->cpu[SATURN_SLAVE];
    const SaturnSmpcEvent system_event = saturn_smpc_advance(
        &machine->smpc, machine->pads, machine->sound.running, clocks);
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
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, clocks);
        if (sound_result != M68K_STEP_OK)
            return sound_result == M68K_STEP_MISS ? SH2_STEP_NATIVE_MISS : SH2_STEP_UNSUPPORTED;
        saturn_scsp_clock_reset(&machine->sound, hz);
        reset_sprite_video(&machine->vdp1);
        saturn_vdp2_clock_reset(&machine->vdp2, clocks, wide);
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
    saturn_cd_advance(&machine->cd, clocks);
    const unsigned video_edges = saturn_vdp2_advance(&machine->vdp2, clocks);
    if (video_edges & SATURN_VBLANK_IN) {
        machine->vblank = true;
        machine->scu.irq_pending |= SCU_IRQ_VBLANK_IN;
        saturn_smpc_vblank_in(&machine->smpc, clocks);
    }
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
            dma_triggers |= saturn_scu_advance_timers(&machine->scu, clocks, video_edges, video->line,
                                                     video->raster_deadline - video->line_blank_clocks);
        }
        machine->vdp1.wide_native_width = (machine->vdp2.tvmd & 1) ? 352 : 320;
        const SaturnVdp1Result draw = saturn_vdp1_advance(&machine->vdp1, clocks,
                                                        (video_edges & SATURN_VBLANK_OUT) != 0);
        if (draw == SATURN_VDP1_DRAW_END) {
            machine->scu.irq_pending |= SCU_IRQ_DRAW_END;
            dma_triggers |= 1u << 6;
        }
        if (draw == SATURN_VDP1_UNSUPPORTED)
            return SH2_STEP_UNSUPPORTED;
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, clocks);
        const bool sound_irq = saturn_scsp_main_irq(&machine->sound);
        if (sound_irq && !machine->sound_irq_line) {
            machine->scu.irq_pending |= SCU_IRQ_SOUND;
            dma_triggers |= 1u << 5;
        }
        machine->sound_irq_line = sound_irq;
        if ((dma_triggers & machine->scu.dma_start_factors) || machine->scu.dma_deadline)
            saturn_scu_advance_dma(&machine->scu, clocks, dma_triggers, scu_dma_read, scu_dma_write, master);
        SaturnScuDsp *dsp = &machine->scu.dsp;
        if ((dsp->flags & SCU_DSP_EXEC) || dsp->single_step || dsp->dma_count) {
            machine->scu_dsp_status = saturn_scu_dsp_advance(dsp, clocks, scu_dma_read, scu_dma_write, master);
            if (dsp->end_irq) {
                dsp->end_irq = false;
                machine->scu.irq_pending |= SCU_IRQ_DSP_END;
            }
            if (machine->scu_dsp_status == SATURN_SCU_DSP_MISS)
                return SH2_STEP_NATIVE_MISS;
            if (machine->scu_dsp_status != SATURN_SCU_DSP_OK)
                return SH2_STEP_UNSUPPORTED;
        }
        if (sound_result == M68K_STEP_MISS)
            return SH2_STEP_NATIVE_MISS;
        if (sound_result != M68K_STEP_OK)
            return SH2_STEP_UNSUPPORTED;
    }
    return result;
}

#ifdef SATURNLLR_BOARD_DEADLINES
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
    uint64_t deadline = saturn_scsp_deadline(&machine->sound);
    earlier_event(&deadline, machine->smpc.completion_clock);
    earlier_event(&deadline, cd->command_deadline);
    earlier_event(&deadline, cd->report_deadline);
    earlier_event(&deadline, cd->drive_deadline);
    earlier_event(&deadline, cd->auth_deadline);
    earlier_event(&deadline, cd->directory_deadline);
    earlier_event(&deadline, machine->vdp2.raster_deadline);
    if (machine->vdp1.drawing)
        earlier_event(&deadline, machine->vdp1.draw_clock);
    earlier_event(&deadline, scu->timer_deadline);
    earlier_event(&deadline, scu->dma_deadline);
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
    return deadline;
}
#endif

Sh2StepResult saturn_machine_step(SaturnMachine *machine)
{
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
        return result;
    }
    machine->board_deadline = UINT64_MAX;
#endif
    result = advance_board(machine, clocks, result);
#ifdef SATURNLLR_BOARD_DEADLINES
    refresh_master_irq(machine);
    /* DMA near the end of this pass can write a device whose turn has
       already passed. Its invalidation requests another pass. */
    if (result == SH2_STEP_OK && machine->board_deadline)
        machine->board_deadline = board_deadline(machine, clocks);
    else if (result != SH2_STEP_OK)
        machine->board_deadline = 0;
#endif
    return result;
}

Sh2StepResult saturn_machine_run_frame(SaturnMachine *machine)
{
    const uint64_t current = machine->frames;
    Sh2StepResult result;
    do {
        result = saturn_machine_step(machine);
    } while (result == SH2_STEP_OK && current == machine->frames);
    return result;
}

uint64_t saturn_machine_frame_count(const SaturnMachine *machine)
{
    return machine->frames;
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
#ifdef SATURNLLR_SH2_INTERPRETER
    *native = 0;
    *interpreted = machine->sound.dsp_retired_steps;
#else
    *native = machine->sound.dsp_retired_steps;
    *interpreted = 0;
#endif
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
    *bytes = sizeof(machine->vdp1.framebuffer);
    *draw_buffer = machine->vdp1.draw_buffer;
    return (const uint8_t *)&machine->vdp1.framebuffer;
}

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
    const SaturnVdp1 *sprites = &machine->vdp1;
    return saturn_vdp2_render(&machine->vdp2, sprites->framebuffer[sprites->draw_buffer ^ 1],
                              rgb, capacity, width, height);
}

bool saturn_machine_enable_wide_video(SaturnMachine *machine)
{
    if (!machine->vdp1.wide_frames)
        machine->vdp1.wide_frames = calloc(2, SATURN_VDP1_WIDE_FRAME_SIZE);
    return machine->vdp1.wide_frames != NULL;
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
    machine->vdp1.wide_timing = machine->video_margin_320 || machine->video_margin_352;
}

unsigned saturn_machine_wide_margin(const SaturnMachine *machine, unsigned *native_width)
{
    const bool wide_clock = (machine->vdp2.tvmd & 1) != 0;
    *native_width = wide_clock ? 352 : 320;
    if (!(machine->vdp2.registers[0x020 / 2] & 0x10))
        return 0;
    return wide_clock ? machine->video_margin_352 : machine->video_margin_320;
}

bool saturn_sh2_wide_frustum(const Sh2Context *context, int32_t depth, int32_t lateral)
{
    const SaturnCpu *cpu = context->user;
    unsigned native;
    const unsigned margin = saturn_machine_wide_margin(cpu->machine, &native);
    if (!margin || depth <= 0)
        return depth > lateral;

    /* The original comparison is depth > |camera X| - object radius.
       Widen the cone and retain the original bounding radius. */
    return (int64_t)depth * (native + 2 * margin) > (int64_t)lateral * native;
}

unsigned saturn_sh2_wide_margin(const Sh2Context *context)
{
    const SaturnCpu *cpu = context->user;
    unsigned native_width;
    return saturn_machine_wide_margin(cpu->machine, &native_width);
}

bool saturn_machine_render_wide_frame(const SaturnMachine *machine, unsigned margin, unsigned side_layers,
                                       uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    const SaturnVdp1 *sprites = &machine->vdp1;
    const unsigned index = sprites->draw_buffer ^ 1;
    const uint8_t *wide = sprites->wide_frames;
    if (wide)
        wide += index * SATURN_VDP1_WIDE_FRAME_SIZE;
    return saturn_vdp2_render_wide(&machine->vdp2, sprites->framebuffer[index], wide, margin, side_layers,
                                   rgb, capacity, width, height);
}
