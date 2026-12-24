#include "battery.h"

#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); return 1; } } while (0)

/* Only what a battery file holds, in place of the whole console. */
struct SaturnMachine {
    SaturnBattery battery;
    uint64_t writes;
};

uint64_t saturn_machine_backup_writes(const SaturnMachine *machine)
{
    return machine->writes;
}

void saturn_machine_get_battery(SaturnMachine *machine, SaturnBattery *battery)
{
    *battery = machine->battery;
}

bool saturn_machine_load_battery(SaturnMachine *machine, const SaturnBattery *battery)
{
    machine->battery = *battery;
    return true;
}

static const char path[] = "autosave.battery", unfinished[] = "autosave.battery.unfinished";

static int holds(const char *file, unsigned expected)
{
    SaturnMachine other = {0};
    return saturn_battery_read(file, &other) && other.battery.backup_ram[100] == expected;
}

static int saved(unsigned expected)
{
    return holds(path, expected);
}

int main(void)
{
    static SaturnMachine machine;
    SaturnBatterySaver saver = {0};
    remove(path);
    remove(unfinished);
    machine.battery.backup_ram[100] = 1;
    for (unsigned field = 0; field < 100; ++field)
        CHECK(saturn_battery_autosave(&saver, path, &machine));
    CHECK(saved(0)); /* A run that saves nothing leaves no file. */

    /* The game stores for 200 fields, never pausing for long. Nothing half written reaches the file. */
    for (unsigned field = 0; field < 200; ++field) {
        machine.battery.backup_ram[100] = (uint8_t)(field + 2);
        machine.writes += field % 20 == 0;
        CHECK(saturn_battery_autosave(&saver, path, &machine));
        CHECK(saved(0));
    }
    unsigned fields = 0;
    for (; !saved(201) && fields < 100; ++fields)
        CHECK(saturn_battery_autosave(&saver, path, &machine));
    CHECK(fields > 5 && fields <= 30);

    /* Without another store the file is left alone, and a later one saves again. */
    remove(path);
    for (unsigned field = 0; field < 100; ++field)
        CHECK(saturn_battery_autosave(&saver, path, &machine));
    CHECK(saved(0));
    machine.battery.backup_ram[100] = 77;
    ++machine.writes;
    for (unsigned field = 0; field < 100; ++field)
        CHECK(saturn_battery_autosave(&saver, path, &machine));
    CHECK(saved(77));

    /* Stores that never pause are written now and then. */
    unsigned writes = 0;
    remove(path);
    for (unsigned field = 0; field < 1300; ++field) {
        ++machine.writes;
        CHECK(saturn_battery_autosave(&saver, path, &machine));
        if (saved(77)) {
            ++writes;
            remove(path);
        }
    }
    CHECK(writes == 2);

    /* A file that cannot be written is tried again, but not every field. */
    unsigned failures = 0;
    for (unsigned field = 0; field < 1300; ++field)
        failures += !saturn_battery_autosave(&saver, "missing-folder/autosave.battery", &machine);
    CHECK(failures == 3);
    machine.battery.backup_ram[100] = 78;
    for (unsigned field = 0; field < 600; ++field)
        CHECK(saturn_battery_autosave(&saver, path, &machine) );
    CHECK(saved(78));

    /* A run that stops keeps a save the file does not have yet, and never replaces a whole one with half of one. */
    machine.battery.backup_ram[100] = 79;
    ++machine.writes;
    for (unsigned field = 0; field < 5; ++field)
        CHECK(saturn_battery_autosave(&saver, path, &machine));
    CHECK(saved(78) && saturn_battery_finish(&saver, path, &machine, true) && saved(79));
    machine.battery.backup_ram[100] = 80;
    ++machine.writes;
    CHECK(saturn_battery_finish(&saver, path, &machine, true) && saved(79) && holds(unfinished, 80));
    CHECK(saturn_battery_autosave(&saver, path, &machine) && saturn_battery_finish(&saver, path, &machine, true) && saved(79));
    CHECK(saturn_battery_finish(&saver, path, &machine, false) && saved(80));
    remove(path);
    saver.saved = machine.writes;
    CHECK(saturn_battery_finish(&saver, path, &machine, true) && saved(0)); /* Nothing new to keep. */
    return 0;
}
