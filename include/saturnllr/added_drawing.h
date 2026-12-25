#ifndef SATURNLLR_ADDED_DRAWING_H
#define SATURNLLR_ADDED_DRAWING_H

#include "saturnllr/machine.h"

/* Polygons that a title draws beside those in its game's own VDP1 list, such as what the game leaves out beyond a distance.
 * They take no room in the game's memory and none of its time, and no register shows them. Their textures are in VDP1 RAM. */
#ifdef __cplusplus
extern "C" {
#endif
enum { SATURN_ADDED_POLYGONS = 49152, SATURN_ADDED_PLACES = 2048 };
typedef struct {
    uint8_t command[32]; /* As VDP1 reads it. The link is not used. */
    uint16_t shade[4];   /* The shading table, one color for each corner, of a command with 0 for its table's address. */
} SaturnAddedPolygon;
/* The polygons from first on that are drawn right before the game's command at that address in VDP1 RAM. The command has
 * these bytes there, from byte `from` on. A game fills a list some time before VDP1 draws it, so these say which of the last
 * lists goes with the one being drawn. A place whose bytes are not there is left out and counted. */
enum { SATURN_ADDED_BYTES = 12 };
typedef struct {
    uint32_t address, first, count;
    uint8_t from, size, bytes[SATURN_ADDED_BYTES];
} SaturnAddedPlace;
typedef struct {
    unsigned most_polygons;  /* In one list, of SATURN_ADDED_POLYGONS. */
    /* left_out: no room. misplaced: polygons without their command. undrawn: lists that never went with a drawn one. */
    uint64_t lists, polygons, left_out, misplaced, undrawn;
} SaturnAddedReport;
/* Room for the next list, or NULL without memory. It stays the title's to fill until saturn_machine_add_drawing. */
SaturnAddedPolygon *saturn_machine_added_polygons(SaturnMachine *machine);
/* Takes the filled room as the list that goes with the game's newest. left_out had no room. */
void saturn_machine_add_drawing(SaturnMachine *machine, const SaturnAddedPlace *places, unsigned place_count,
                                unsigned polygons, unsigned left_out);
void saturn_machine_added_report(const SaturnMachine *machine, SaturnAddedReport *report);

/* For a title's functions at the call sites of its title.json (SaturnTitleCall). They run between two instructions of the game,
 * with margin 0 while the picture has its original width. */
/* size bytes of work RAM or VDP1 RAM as they are now, or NULL if they are not all there. The title only reads the latter. */
uint8_t *saturn_machine_work_ram(SaturnMachine *machine, uint32_t address, uint32_t size);
/* More RAM than the console has, for a title that lengthens a list of its game's. The first call puts it on the empty
 * cartridge bus, where both SH-2s then find it at SATURN_TITLE_RAM, and it stays. It starts as zeros. NULL without memory. */
enum { SATURN_TITLE_RAM = 0x02800000, SATURN_TITLE_RAM_SIZE = 1 << 20 };
uint8_t *saturn_machine_title_ram(SaturnMachine *machine);
/* From now on both SH-2s do their work in 1/times of the clocks while the picture is wide, for a title that gives its game
 * more to do. All else keeps its time. 1, as at power-on, is the console's speed. A title goes back to it as soon as the
 * work is done, or the host pays for the faster waiting too. */
void saturn_machine_set_speed(SaturnMachine *machine, unsigned times);
/* The margin of a wide scene at 352 dots, whatever scene there is now: a game lists what is near while it still loads. */
unsigned saturn_machine_wide_shape(const SaturnMachine *machine);
#ifdef __cplusplus
}
#endif
#endif
