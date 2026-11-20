#include "saturnllr/machine.h"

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
enum { SMPC_RESDISA = 0x1a, SMPC_RESENAB = 0x19, SMPC_RESD_CLOCKS = 807 };

typedef struct {
    uint64_t completion_clock;
    uint8_t command;
    bool busy, reset_disabled;
} SaturnSmpc;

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
    SaturnFirmwareCopy copy;
    uint8_t low_ram[WORK_RAM_SIZE];
    uint8_t high_ram[WORK_RAM_SIZE];
    uint8_t backup[BACKUP_RAM_SIZE];
    uint16_t sdram_mode;
    uint32_t scu_refresh, scu_select;
    SaturnSmpc smpc;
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

static uint32_t load_be(const uint8_t *bytes, unsigned size)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value = (value << 8) | bytes[i];
    return value;
}

static void store_be(uint8_t *bytes, unsigned size, uint32_t value)
{
    while (size) {
        bytes[--size] = (uint8_t)value;
        value >>= 8;
    }
}

static Sh2BusResult fault(SaturnCpu *cpu, uint32_t address, unsigned size, uint32_t value,
                          bool write, bool instruction)
{
    cpu->machine->fault = (SaturnBusFault){address, value, size, write, instruction};
    return SH2_BUS_FAULT;
}

/* SCU register select and A-bus refresh. See ST-097-R5 section 5. */
static bool scu_read(const SaturnMachine *machine, uint32_t address, unsigned size, uint32_t *value)
{
    if (size != 4)
        return false;
    switch (address) {
    case 0x05fe00c0: *value = machine->scu_refresh; return true;
    case 0x05fe00c4: *value = machine->scu_select; return true;
    case 0x05fe00c8: *value = 4; return true;
    default: return false;
    }
}

static bool scu_write(SaturnMachine *machine, uint32_t address, unsigned size, uint32_t value)
{
    if (size != 4)
        return false;
    switch (address) {
    case 0x05fe00c0: machine->scu_refresh = value & 31; return true;
    case 0x05fe00c4: machine->scu_select = value & 1; return true;
    default: return false;
    }
}

/* Byte registers on the odd lane of the SMPC's 16-bit bus. Only the
   reset-button commands are currently implemented (ST-169-R1, section 2.3). */
static bool smpc_read(const SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t *value)
{
    if (size != 1 || address < 0x00100000 || address >= 0x00180000)
        return false;
    switch (address & 0x7f) {
    case 0x5f: *value = smpc->command; return true;
    case 0x61: *value = 0; return true; // reset switch released
    case 0x63: *value = smpc->busy; return true;
    default: return false;
    }
}

static bool smpc_write(SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks)
{
    if (size != 1 || address < 0x00100000 || address >= 0x00180000)
        return false;
    switch (address & 0x7f) {
    case 0x1f:
        if (smpc->completion_clock || (value != SMPC_RESDISA && value != SMPC_RESENAB))
            return false;
        smpc->busy = true;
        smpc->command = (uint8_t)value;
        smpc->completion_clock = clocks + SMPC_RESD_CLOCKS;
        return true;
    case 0x63:
        if (!smpc->completion_clock)
            smpc->busy = (value & 1) != 0;
        return true;
    default:
        return false;
    }
}

static void smpc_advance(SaturnSmpc *smpc, uint64_t clocks)
{
    if (smpc->completion_clock && clocks >= smpc->completion_clock) {
        smpc->completion_clock = 0;
        smpc->busy = false;
        smpc->reset_disabled = smpc->command == SMPC_RESDISA;
    }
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
            *value = load_be(bytes, size);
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
        if (!instruction && (smpc_read(&machine->smpc, physical, size, value) ||
                             scu_read(machine, physical, size, value)))
            return SH2_BUS_OK;
    } else if (sh7604_cache_array_read(&cpu->cache, address, size, value)) {
        return SH2_BUS_OK;
    } else if (!instruction) {
        unsigned wait = 0;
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
            store_be(bytes, size, value);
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
        if (smpc_write(&machine->smpc, physical, size, value, cpu->stats.elapsed_clocks) ||
            scu_write(machine, physical, size, value))
            return SH2_BUS_OK;
    } else {
        unsigned wait = 0;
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
                                     SaturnFirmwareCopy copy)
{
    if (!bios || size != SATURN_BIOS_SIZE ||
        (copy.size && ((copy.ram_base | copy.rom_offset | copy.size) & 1 ||
            copy.rom_offset >= size || copy.size > size - copy.rom_offset ||
            copy.ram_base < 0x06000000 || copy.ram_base >= 0x06100000 ||
            copy.size > 0x06100000 - copy.ram_base)))
        return NULL;
    SaturnMachine *machine = calloc(1, sizeof(*machine));
    if (machine) {
        machine->bios = bios;
        machine->firmware = firmware;
        machine->copy = copy;
    }
    return machine;
}

void saturn_machine_destroy(SaturnMachine *machine)
{
    free(machine);
}

Sh2StepResult saturn_machine_power_on(SaturnMachine *machine)
{
    static const Sh2Bus bus = {read_data, write_data, fetch_word};
    memset(machine->low_ram, 0, sizeof(machine->low_ram));
    memset(machine->high_ram, 0, sizeof(machine->high_ram));
    memset(machine->cpu, 0, sizeof(machine->cpu));
    machine->sdram_mode = 0;
    machine->scu_refresh = 0;
    machine->scu_select = 0;
    machine->smpc = (SaturnSmpc){.reset_disabled = true};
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
    uint32_t physical, rom_pc;
    if (!external_address(context->state.pc, &physical))
        return SH2_STEP_NATIVE_MISS;
    const bool copied = physical - machine->copy.ram_base < machine->copy.size;
    if (rom_address(machine, physical))
        rom_pc = physical & (SATURN_BIOS_SIZE - 1);
    else if (copied)
        rom_pc = machine->copy.rom_offset + (physical - machine->copy.ram_base);
    else
        return SH2_STEP_NATIVE_MISS;
    const Sh2NativeOp execute = sh2_native_lookup(
        machine->firmware, rom_pc, word);
    if (!execute)
        return SH2_STEP_NATIVE_MISS;
    result = execute(context);
    if (result == SH2_STEP_OK) {
        ++cpu->stats.native_steps;
        cpu->stats.native_work_ram_steps += copied;
    }
#endif
    const uint64_t retired = context->state.cycles - before;
    cpu->stats.elapsed_clocks += retired;
    sh7604_bsc_advance(&cpu->bsc, retired);
    smpc_advance(&machine->smpc, cpu->stats.elapsed_clocks);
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

bool saturn_machine_fetch_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word)
{
    uint32_t physical;
    if ((pc & 1) || !external_address(pc, &physical))
        return false;
    const uint8_t *bytes = rom_address(machine, physical);
    if (!bytes)
        return false;
    *word = (uint16_t)load_be(bytes, 2);
    return true;
}
