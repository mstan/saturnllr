#include "saturnllr/machine.h"
#include "cd_block.h"
#include "memory.h"
#include "scsp.h"
#include "scu.h"
#include "smpc.h"
#include "vdp1.h"
#include "vdp2.h"

#include "sh2_recomp/sh7604_bsc.h"
#include "sh2_recomp/sh7604_cache.h"
#include "sh2_recomp/sh7604_divu.h"
#include "sh2_recomp/sh7604_dmac.h"
#include "sh2_recomp/sh7604_frt.h"
#ifdef SATURNLLR_SH2_INTERPRETER
#include "sh2_recomp/interpreter.h"
#endif

#include <stdlib.h>
#include <string.h>

enum { WORK_RAM_SIZE = 1024 * 1024, BACKUP_RAM_SIZE = 32 * 1024 };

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
    const uint8_t *bios;
    const Sh2Catalog *firmware;
    const SaturnFirmwareCopy *copies;
    size_t copy_count;
    const Sh2Catalog *const *ram_catalogs;
    size_t ram_catalog_count;
    const M68kStepModule *sound_program;
    const SaturnScspDspCatalog *dsp_catalog;
    uint8_t low_ram[WORK_RAM_SIZE];
    uint8_t high_ram[WORK_RAM_SIZE];
    uint8_t backup[BACKUP_RAM_SIZE];
    uint16_t sdram_mode;
    SaturnScu scu;
    SaturnSmpc smpc;
    SaturnDigitalPad pads[2];
    SaturnVdp1 vdp1;
    SaturnVdp2 vdp2;
    SaturnDiscSource disc;
    SaturnCdBlock cd;
    SaturnScsp sound;
    SaturnAudioSink audio_sink;
    void *audio_user;
    bool sound_irq_line;
    SaturnCpu cpu[2];
    SaturnBusFault fault;
};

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
                const unsigned index = (physical >> 1) & (BACKUP_RAM_SIZE - 1);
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

static Sh2BusResult write_data(void *user, uint32_t address, unsigned size, uint32_t value)
{
    SaturnCpu *cpu = user;
    SaturnMachine *machine = cpu->machine;
    uint32_t physical;
    if (external_address(address, &physical)) {
        uint8_t *bytes = work_ram(machine, physical);
        if (bytes) {
            saturn_write_be(bytes, size, value);
            if (address == physical)
                sh7604_cache_write(&cpu->cache, &cpu->system, address, size, value);
            return SH2_BUS_OK;
        }
        if (physical >= 0x00180000 && physical < 0x00200000) {
            for (unsigned i = size; i != 0; --i) {
                const uint32_t lane = physical + i - 1;
                if (lane & 1)
                    machine->backup[(lane >> 1) & (BACKUP_RAM_SIZE - 1)] = (uint8_t)value;
                value >>= 8;
            }
            return SH2_BUS_OK;
        }
        if (physical >= 0x02000000 && physical < 0x05000000)
            return SH2_BUS_OK; /* The empty slot has no storage or registers. */
        if (saturn_smpc_write(&machine->smpc, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_cd_write(&machine->cd, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_scsp_write(&machine->sound, physical, size, value) ||
            saturn_vdp1_write(&machine->vdp1, physical, size, value, cpu->stats.elapsed_clocks) ||
            saturn_vdp2_write(&machine->vdp2, physical, size, value) ||
            saturn_scu_write(&machine->scu, physical, size, value))
            return SH2_BUS_OK;
    } else {
        unsigned wait = 0;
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
    free(machine);
}

bool saturn_machine_set_sound_program(SaturnMachine *machine, const M68kStepModule *program)
{
    if (program && !m68k_step_module_valid(program))
        return false;
    machine->sound_program = program;
    return true;
}

bool saturn_machine_set_dsp_catalog(SaturnMachine *machine, const SaturnScspDspCatalog *catalog)
{
    if (!saturn_scsp_dsp_catalog_valid(catalog))
        return false;
    machine->dsp_catalog = catalog;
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
    machine->ram_catalogs = catalogs;
    machine->ram_catalog_count = count;
    return true;
}

Sh2StepResult saturn_machine_power_on(SaturnMachine *machine)
{
    static const Sh2Bus bus = {read_data, write_data, fetch_word};
    memset(machine->low_ram, 0, sizeof(machine->low_ram));
    memset(machine->high_ram, 0, sizeof(machine->high_ram));
    memset(machine->cpu, 0, sizeof(machine->cpu));
    machine->sdram_mode = 0;
    saturn_scu_power_on(&machine->scu);
    saturn_scsp_power_on(&machine->sound, machine->sound_program);
    machine->sound.dsp_catalog = machine->dsp_catalog;
    machine->sound.audio_sink = machine->audio_sink;
    machine->sound.audio_user = machine->audio_user;
    machine->sound_irq_line = false;
    saturn_cd_reset(&machine->cd, machine->disc.layout.track_count ? &machine->disc : NULL);
    saturn_smpc_power_on(&machine->smpc);
    saturn_vdp1_power_on(&machine->vdp1);
    saturn_vdp2_power_on(&machine->vdp2);
    machine->fault = (SaturnBusFault){0};
    for (unsigned i = 0; i < 2; ++i) {
        SaturnCpu *cpu = &machine->cpu[i];
        cpu->machine = machine;
        sh2_init(&cpu->context, &bus, cpu);
        sh7604_bsc_power_on(&cpu->bsc, i == SATURN_SLAVE);
        sh7604_system_power_on(&cpu->system);
        sh7604_frt_power_on(&cpu->frt);
    }
    /* SMPC holds the slave in reset at power-on. */
    return sh2_power_on(&machine->cpu[SATURN_MASTER].context);
}

Sh2StepResult saturn_machine_step(SaturnMachine *machine)
{
    SaturnCpu *cpu = &machine->cpu[SATURN_MASTER];
    Sh2Context *context = &cpu->context;
    uint8_t external_vector = 0;
    const unsigned priority = saturn_scu_interrupt(&machine->scu, &external_vector);
    if (context->interrupt_stage || (priority && sh2_interrupt_ready(context, priority))) {
        const uint8_t vector = (cpu->system.interrupt_control & 1) ? external_vector :
                               (uint8_t)(0x40 + priority / 2);
        if (!context->interrupt_stage)
            saturn_scu_ack_interrupt(&machine->scu, external_vector);
        const uint64_t before_irq = context->state.cycles;
        const Sh2StepResult irq = sh2_interrupt(context, priority, vector);
        if (irq != SH2_STEP_OK)
            return irq;
        ++cpu->stats.interrupts;
        const uint64_t clocks = context->state.cycles - before_irq;
        cpu->stats.elapsed_clocks += clocks;
        sh7604_bsc_advance(&cpu->bsc, clocks);
    }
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
    Sh2NativeOp execute = NULL;
    const bool in_work_ram = work_ram(machine, physical) != NULL;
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
    if (!execute)
        return SH2_STEP_NATIVE_MISS;
    result = execute(context);
    if (result == SH2_STEP_OK) {
        ++cpu->stats.native_steps;
        cpu->stats.native_work_ram_steps += in_work_ram;
    }
#endif
    const uint64_t retired = context->state.cycles - before;
    cpu->stats.elapsed_clocks += retired;
    sh7604_bsc_advance(&cpu->bsc, retired);
    const SaturnSmpcEvent system_event = saturn_smpc_advance(
        &machine->smpc, machine->pads, machine->sound.running, cpu->stats.elapsed_clocks);
    if (system_event == SATURN_SMPC_INTERRUPT)
        machine->scu.irq_pending |= SCU_IRQ_SMPC;
    if (system_event == SATURN_SMPC_SOUND_START || system_event == SATURN_SMPC_SOUND_STOP)
        saturn_scsp_run_cpu(&machine->sound, system_event == SATURN_SMPC_SOUND_START,
                           cpu->stats.elapsed_clocks);
    saturn_cd_advance(&machine->cd, cpu->stats.elapsed_clocks);
    const unsigned video_edges = saturn_vdp2_advance(&machine->vdp2, cpu->stats.elapsed_clocks);
    if (video_edges & SATURN_VBLANK_IN) {
        machine->scu.irq_pending |= SCU_IRQ_VBLANK_IN;
        saturn_smpc_vblank_in(&machine->smpc, cpu->stats.elapsed_clocks);
    }
    if (video_edges & SATURN_VBLANK_OUT)
        machine->scu.irq_pending |= SCU_IRQ_VBLANK_OUT;
    if (video_edges & SATURN_HBLANK_IN)
        machine->scu.irq_pending |= SCU_IRQ_HBLANK_IN;
    if (result == SH2_STEP_OK) {
        const SaturnVdp1Result draw = saturn_vdp1_advance(&machine->vdp1, cpu->stats.elapsed_clocks,
                                                        (video_edges & SATURN_VBLANK_OUT) != 0);
        if (draw == SATURN_VDP1_DRAW_END)
            machine->scu.irq_pending |= SCU_IRQ_DRAW_END;
        if (draw == SATURN_VDP1_UNSUPPORTED)
            return SH2_STEP_UNSUPPORTED;
        const M68kStepResult sound_result = saturn_scsp_advance(&machine->sound, cpu->stats.elapsed_clocks);
        const bool sound_irq = saturn_scsp_main_irq(&machine->sound);
        if (sound_irq && !machine->sound_irq_line)
            machine->scu.irq_pending |= SCU_IRQ_SOUND;
        machine->sound_irq_line = sound_irq;
        if (sound_result == M68K_STEP_MISS)
            return SH2_STEP_NATIVE_MISS;
        if (sound_result != M68K_STEP_OK)
            return SH2_STEP_UNSUPPORTED;
    }
    return result;
}

const Sh2State *saturn_machine_cpu_state(const SaturnMachine *machine, unsigned cpu)
{
    return &machine->cpu[cpu].context.state;
}

SaturnCpuStats saturn_machine_cpu_stats(const SaturnMachine *machine, unsigned cpu)
{
    return machine->cpu[cpu].stats;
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

bool saturn_machine_fetch_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word)
{
    uint32_t physical;
    if ((pc & 1) || !external_address(pc, &physical))
        return false;
    const uint8_t *bytes = rom_address(machine, physical);
    if (!bytes)
        return false;
    *word = (uint16_t)saturn_read_be(bytes, 2);
    return true;
}

const M68kStepState *saturn_machine_sound_state(const SaturnMachine *machine)
{
    return &machine->sound.cpu.state;
}

M68kStepResult saturn_machine_sound_status(const SaturnMachine *machine)
{
    return machine->sound.result;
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
