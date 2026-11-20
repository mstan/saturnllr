#ifndef SATURNLLR_VDP2_H
#define SATURNLLR_VDP2_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t vram[512 * 1024], cram[4096];
    uint16_t tvmd, ram_control, registers[0x120 / 2];
} SaturnVdp2;

/* The initial NTSC raster, video memory and display-control registers. */
bool saturn_vdp2_read(const SaturnVdp2 *video, uint32_t address, unsigned size,
                      uint64_t system_clocks, uint32_t *value);
bool saturn_vdp2_write(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t value);

#endif
