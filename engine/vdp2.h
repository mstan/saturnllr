#ifndef SATURNLLR_VDP2_H
#define SATURNLLR_VDP2_H

#include "saturnllr/machine.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SATURN_VDP2_VRAM_BYTES = 512 * 1024, SATURN_VDP2_CRAM_BYTES = 4096 };
#ifdef SATURNLLR_GPU_VIDEO
enum { SATURN_VDP2_UPLOAD_PAGE = 4096, SATURN_VDP2_UPLOAD_PAGES = SATURN_VDP2_VRAM_BYTES / SATURN_VDP2_UPLOAD_PAGE };
#endif

typedef struct {
    uint8_t vram[SATURN_VDP2_VRAM_BYTES], cram[SATURN_VDP2_CRAM_BYTES];
    uint16_t tvmd, ram_control, external_enable, horizontal_latch, vertical_latch;
    uint16_t registers[0x120 / 2];
    uint64_t raster_deadline, scan_clock, line_start;
    unsigned line, line_blank_clocks;
    bool hblank, wide_clock;
    struct SaturnProfiler *profile;
    const SaturnWideHudLayout *wide_hud;
#ifdef SATURNLLR_GPU_VIDEO
    uint64_t vram_upload_pages[SATURN_VDP2_UPLOAD_PAGES / 64];
    bool cram_upload_needed;
#endif
} SaturnVdp2;

/* HRESO 2 and 3 put 640 or 704 dots in the display time of 320 or 352. */
static inline bool saturn_vdp2_high_resolution(const SaturnVdp2 *video)
{
    return (video->tvmd & 2) != 0;
}

enum { SATURN_VBLANK_IN = 1, SATURN_VBLANK_OUT = 2, SATURN_HBLANK_IN = 4 };
void saturn_vdp2_power_on(SaturnVdp2 *video);
void saturn_vdp2_clock_reset(SaturnVdp2 *video, uint64_t clocks, bool wide);
unsigned saturn_vdp2_advance(SaturnVdp2 *video, uint64_t clocks);
uint64_t saturn_vdp2_event_deadline(const SaturnVdp2 *video, bool horizontal);
/* Master clocks in one NTSC field at the current dot clock and resolution. */
uint32_t saturn_vdp2_field_clocks(const SaturnVdp2 *video);
/* The initial NTSC raster, video memory and display-control registers. */
bool saturn_vdp2_read(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t *value);
bool saturn_vdp2_read_at(SaturnVdp2 *video, uint32_t address, unsigned size, uint64_t clocks, uint32_t *value);
bool saturn_vdp2_write(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t value);
#ifdef SATURNLLR_GPU_VIDEO
void saturn_vdp2_mark_vram(SaturnVdp2 *video, unsigned offset, unsigned bytes);
#endif
bool saturn_vdp2_render(const SaturnVdp2 *video, const uint8_t *sprites, uint8_t *rgb,
                        size_t capacity, unsigned *width, unsigned *height);
/* The margin counts normal-resolution dots. A high-resolution picture has two columns for each. */
bool saturn_vdp2_render_wide(const SaturnVdp2 *video, const uint8_t *sprites, const uint8_t *wide_sprites,
                             unsigned margin, unsigned side_layers, uint8_t *rgb,
                             size_t capacity, unsigned *width, unsigned *height);

#endif
