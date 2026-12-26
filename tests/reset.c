#include "saturnllr/machine.h"
#include "sh2_recomp/operations.h"

#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

static Sh2StepResult mov_l(Sh2Context *cpu)
{
    return sh2_op_mov_l_pc(cpu, 0, 4);
}

static Sh2StepResult nop(Sh2Context *cpu)
{
    return sh2_retire(cpu, 1);
}

static void miss_sink(void *user, unsigned cpu, uint64_t frame, uint32_t pc, uint16_t word)
{
    bool *seen = user;
    *seen = cpu == SATURN_MASTER && frame == 0 && pc == 0x14 && word == 0xe12a;
}

int main(void)
{
    // Reset into the uncacheable mirror and load a PC-relative literal.
    static const uint8_t bios[SATURN_BIOS_SIZE] = {
        [0] = 0x20, [3] = 0x10, [4] = 0x06, [6] = 0x20,
        [0x10] = 0xd0, [0x11] = 1, [0x12] = 0, [0x13] = 9,
        [0x14] = 0xe1, [0x15] = 0x2a,
        [0x18] = 0x12, [0x19] = 0x34, [0x1a] = 0x56, [0x1b] = 0x78
    };
    static const Sh2NativeEntry entries[] = {
        {0x10, 0xd001, mov_l}, {0x12, 0x0009, nop}, {0x14, 0x0009, nop}
    };
    static const Sh2Catalog catalog = {entries, sizeof(entries) / sizeof(*entries)};
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    SaturnBattery battery = {0};
    saturn_machine_get_battery(machine, &battery);
    CHECK(!battery.rtc_set && battery.rtc[0] == 0x19);
    battery.rtc_set = true;
    battery.settings[2] = 0x42;
    battery.backup_ram[SATURN_BACKUP_RAM_SIZE - 1] = 0xa5;
    CHECK(saturn_machine_load_battery(machine, &battery));
    battery.rtc[2] = 0;
    CHECK(!saturn_machine_load_battery(machine, &battery));
    SaturnBattery restored = {0};
    saturn_machine_get_battery(machine, &restored);
    CHECK(restored.rtc_set && restored.rtc[2] == 0x5c && restored.settings[2] == 0x42 &&
          restored.backup_ram[SATURN_BACKUP_RAM_SIZE - 1] == 0xa5);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    const Sh2State *slave = saturn_machine_cpu_state(machine, SATURN_SLAVE);
    CHECK(master->pc == 0x20000010 && master->r[15] == 0x06002000 && master->sr == 0xf0);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000012 && master->r[0] == 0x12345678);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(slave->cycles == 0);
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    if (stats.native_steps) {
        CHECK(stats.native_steps == 2 && stats.interpreted_steps == 0);
    } else {
        CHECK(stats.interpreted_steps == 2);
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
        CHECK(master->r[1] == 42 && master->pc == 0x20000016);
        CHECK(saturn_machine_step(machine) == SH2_STEP_UNSUPPORTED);
    }
    if (stats.native_steps) {
        /* The third entry is for another word. The interpreter does that instruction and counts it, or the run stops there. */
        CHECK(master->pc == 0x20000014);
        bool seen = false;
        saturn_machine_set_sh2_miss_sink(machine, miss_sink, &seen);
#ifdef SATURNLLR_STOP_ON_MISS
        CHECK(saturn_machine_step(machine) == SH2_STEP_NATIVE_MISS && seen);
        CHECK(master->r[1] == 0 && master->pc == 0x20000014);
        CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interpreted_steps == 0);
#else
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK && seen);
        CHECK(master->r[1] == 42 && master->pc == 0x20000016);
        CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interpreted_steps == 1);
#endif
    }
    saturn_machine_destroy(machine);
    return 0;
}
