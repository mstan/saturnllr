#ifndef SATURNLLR_MACHINE_H
#define SATURNLLR_MACHINE_H

#include "saturnllr/disc_layout.h"
#include "sh2_recomp/step.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "m68k_step.h"
#ifdef __cplusplus
}
#endif

enum { SATURN_BIOS_SIZE = 512 * 1024, SATURN_MASTER = 0, SATURN_SLAVE = 1 };

typedef struct SaturnMachine SaturnMachine;

typedef struct {
    uint32_t address, value;
    unsigned size;
    bool write, instruction;
} SaturnBusFault;

typedef struct {
    uint64_t native_steps, native_work_ram_steps, interpreted_steps, elapsed_clocks, interrupts;
} SaturnCpuStats;

typedef struct {
    uint32_t ram_base, rom_offset, size;
} SaturnFirmwareCopy;

#ifdef __cplusplus
extern "C" {
#endif

/* Firmware, catalog and copy descriptions are borrowed and must outlive the machine. */
SaturnMachine *saturn_machine_create(const uint8_t *bios, size_t size,
                                     const Sh2Catalog *firmware,
                                     const SaturnFirmwareCopy *copies, size_t copy_count);
void saturn_machine_destroy(SaturnMachine *machine);
/* Provision an optional immutable disc table before power-on. */
bool saturn_machine_set_disc_layout(SaturnMachine *machine, const SaturnDiscLayout *layout);
/* Borrow catalogs for code the guest installs into work RAM. Their addresses are physical. */
bool saturn_machine_set_ram_catalogs(SaturnMachine *machine, const Sh2Catalog *const *catalogs,
                                     size_t count);
/* Set the borrowed native sound program before power-on. */
bool saturn_machine_set_sound_program(SaturnMachine *machine, const M68kStepModule *program);
Sh2StepResult saturn_machine_power_on(SaturnMachine *machine);
Sh2StepResult saturn_machine_step(SaturnMachine *machine);
const Sh2State *saturn_machine_cpu_state(const SaturnMachine *machine, unsigned cpu);
SaturnCpuStats saturn_machine_cpu_stats(const SaturnMachine *machine, unsigned cpu);
const SaturnBusFault *saturn_machine_bus_fault(const SaturnMachine *machine);
bool saturn_machine_fetch_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word);
const M68kStepState *saturn_machine_sound_state(const SaturnMachine *machine);
M68kStepResult saturn_machine_sound_status(const SaturnMachine *machine);
bool saturn_machine_sound_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word);
const uint8_t *saturn_machine_sound_ram(const SaturnMachine *machine, size_t *bytes);
const uint8_t *saturn_machine_high_ram(const SaturnMachine *machine, size_t *bytes);

#ifdef __cplusplus
}
#endif
#endif
