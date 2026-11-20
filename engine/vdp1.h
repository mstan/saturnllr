#ifndef SATURNLLR_VDP1_H
#define SATURNLLR_VDP1_H

#include <stdbool.h>
#include <stdint.h>

enum { SATURN_VDP1_VRAM_SIZE = 512 * 1024 };

typedef struct {
    uint8_t vram[SATURN_VDP1_VRAM_SIZE];
    uint16_t display_mode, frame_control, plot_trigger;
    uint16_t erase_data, erase_upper_left, erase_lower_right;
} SaturnVdp1;

bool saturn_vdp1_read(const SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t *value);
bool saturn_vdp1_write(SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t value);

#endif
