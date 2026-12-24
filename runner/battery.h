#ifndef SATURNLLR_BATTERY_H
#define SATURNLLR_BATTERY_H

#include "saturnllr/machine.h"

bool saturn_battery_read(const char *path, SaturnMachine *machine);
bool saturn_battery_read_required(const char *path, SaturnMachine *machine);
bool saturn_battery_seed_host_clock(SaturnMachine *machine);
/* The game's saves reach the file while it runs, half a second after its last store to the backup RAM.
   A change that never settles is written every ten seconds, and a write that fails is tried again as late. */
typedef struct {
    uint64_t seen, saved;
    unsigned quiet_fields, waiting_fields;
    bool failed;
} SaturnBatterySaver;
/* Once per field. */
bool saturn_battery_autosave(SaturnBatterySaver *saver, const char *path, SaturnMachine *machine);
/* At the end of the run. One that stopped keeps the saves too. If it stopped while the game was storing one,
   the file keeps the last whole state and <path>.unfinished gets the rest. */
bool saturn_battery_finish(SaturnBatterySaver *saver, const char *path, SaturnMachine *machine, bool stopped);
bool saturn_battery_write(const char *path, SaturnMachine *machine);
bool saturn_battery_snapshot(const char *path, SaturnMachine *machine);

#endif
