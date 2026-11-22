#ifndef SATURNLLR_BATTERY_H
#define SATURNLLR_BATTERY_H

#include "saturnllr/machine.h"

bool saturn_battery_read(const char *path, SaturnMachine *machine);
bool saturn_battery_read_required(const char *path, SaturnMachine *machine);
bool saturn_battery_seed_host_clock(SaturnMachine *machine);
bool saturn_battery_write(const char *path, SaturnMachine *machine);
bool saturn_battery_snapshot(const char *path, SaturnMachine *machine);

#endif
