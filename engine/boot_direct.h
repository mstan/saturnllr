#ifndef SATURNLLR_BOOT_DIRECT_H
#define SATURNLLR_BOOT_DIRECT_H

#include "saturnllr/machine.h"

/* The master's PC when an application starts the CD player, a boot ROM service that never returns:
   in the ROM's repeat, where nothing else runs. Direct boot has no CD player, so this ends the game. */
#define SATURN_CD_PLAYER_ENTRY UINT32_C(0x000ffffe)

/* Build the disc-entry state using the supplied ROM and original disc sectors.
   A returned message identifies an unsupported or invalid boot input. */
const char *saturn_boot_direct(const SaturnDiscSource *disc, const uint8_t *bios,
                               uint8_t *high_ram, Sh2State *master);

#endif
