#ifndef SATURNLLR_TESTS_VDP1_SOFTWARE_H
#define SATURNLLR_TESTS_VDP1_SOFTWARE_H

#include <stdbool.h>
#include <stdint.h>
#include "vdp1.h"

/* The frame that the command list draws on an empty one, or NULL for an unsupported command. margins receives the wide
 * frame beside a picture of native_width dots, SATURN_VDP1_WIDE_WIDTH across. */
const uint8_t *software_vdp1_draw(const uint8_t *vram, uint16_t frame_control, unsigned native_width, bool sprite_edges,
                                  SaturnAddedDrawing *added, const uint8_t **margins);

#endif
