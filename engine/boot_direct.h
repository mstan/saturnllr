#ifndef SATURNLLR_BOOT_DIRECT_H
#define SATURNLLR_BOOT_DIRECT_H

#include "saturnllr/machine.h"

/* Build the disc-entry state using the supplied ROM and original disc sectors.
   A returned message identifies an unsupported or invalid boot input. */
const char *saturn_boot_direct(const SaturnDiscSource *disc, const uint8_t *bios,
                               uint8_t *high_ram, Sh2State *master);

#endif
