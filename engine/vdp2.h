#ifndef SATURNLLR_VDP2_H
#define SATURNLLR_VDP2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t vram[512 * 1024], cram[4096];
    uint16_t tvmd, ram_control, external_enable, horizontal_latch, vertical_latch;
    uint16_t registers[0x120 / 2];
    uint64_t raster_deadline, scan_clock, line_start;
    unsigned line, line_blank_clocks;
    bool hblank, wide_clock;
} SaturnVdp2;

enum { SATURN_VBLANK_IN = 1, SATURN_VBLANK_OUT = 2, SATURN_HBLANK_IN = 4 };
void saturn_vdp2_power_on(SaturnVdp2 *video);
void saturn_vdp2_clock_reset(SaturnVdp2 *video, uint64_t clocks, bool wide);
unsigned saturn_vdp2_advance(SaturnVdp2 *video, uint64_t clocks);
/* The initial NTSC raster, video memory and display-control registers. */
bool saturn_vdp2_read(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t *value);
bool saturn_vdp2_write(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t value);
bool saturn_vdp2_render(const SaturnVdp2 *video, const uint8_t *sprites, uint8_t *rgb,
                        size_t capacity, unsigned *width, unsigned *height);
bool saturn_vdp2_render_wide(const SaturnVdp2 *video, const uint8_t *sprites, const uint8_t *wide_sprites,
                             unsigned margin, unsigned side_layers, uint8_t *rgb,
                             size_t capacity, unsigned *width, unsigned *height);

#endif
