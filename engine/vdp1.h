#ifndef SATURNLLR_VDP1_H
#define SATURNLLR_VDP1_H

#include <stdbool.h>
#include <stdint.h>
#include "saturnllr/machine.h"

enum {
    SATURN_VDP1_VRAM_SIZE = 512 * 1024, SATURN_VDP1_FRAME_SIZE = 256 * 1024,
    SATURN_VDP1_WIDE_WIDTH = 512 + 2 * SATURN_WIDE_MAX_MARGIN,
    SATURN_VDP1_WIDE_FRAME_SIZE = SATURN_VDP1_WIDE_WIDTH * 256 * 2,
};

typedef struct {
    uint8_t vram[SATURN_VDP1_VRAM_SIZE];
    uint8_t framebuffer[2][SATURN_VDP1_FRAME_SIZE];
    uint16_t display_mode, frame_control, plot_trigger;
    uint16_t erase_data, erase_upper_left, erase_lower_right;
    uint16_t end_status, last_command, current_command;
    uint64_t draw_clock;
    uint32_t return_command;
    unsigned draw_buffer;
    int wide_native_width;
    bool manual_request, drawing, in_call, wide_timing;
    int local_x, local_y, system_right, system_bottom;
    int user_left, user_top, user_right, user_bottom;
    uint8_t *wide_frames;
} SaturnVdp1;

typedef enum { SATURN_VDP1_IDLE, SATURN_VDP1_DRAW_END, SATURN_VDP1_UNSUPPORTED } SaturnVdp1Result;

void saturn_vdp1_power_on(SaturnVdp1 *video);
bool saturn_vdp1_read(const SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t *value);
bool saturn_vdp1_write(SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks);
SaturnVdp1Result saturn_vdp1_advance(SaturnVdp1 *video, uint64_t clocks, bool new_field);

#endif
