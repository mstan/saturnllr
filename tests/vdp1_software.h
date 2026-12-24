#ifndef SATURNLLR_TESTS_VDP1_SOFTWARE_H
#define SATURNLLR_TESTS_VDP1_SOFTWARE_H

#include <stdint.h>

/* The frame that the command list draws on an empty one, or NULL for an unsupported command. */
const uint8_t *software_vdp1_draw(const uint8_t *vram, uint16_t frame_control);

#endif
