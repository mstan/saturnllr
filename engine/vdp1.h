#ifndef SATURNLLR_VDP1_H
#define SATURNLLR_VDP1_H

#include <stdbool.h>
#include <stdint.h>
#include "saturnllr/added_drawing.h"

enum {
    SATURN_VDP1_VRAM_SIZE = 512 * 1024, SATURN_VDP1_FRAME_SIZE = 256 * 1024,
    /* The margins start beside the picture, which is at most 352 dots of the 512 in the frame. */
    SATURN_VDP1_WIDE_RIGHT = 352 + SATURN_WIDE_MAX_MARGIN > 512 ? 352 + SATURN_WIDE_MAX_MARGIN : 512,
    SATURN_VDP1_WIDE_WIDTH = SATURN_WIDE_MAX_MARGIN + SATURN_VDP1_WIDE_RIGHT,
    SATURN_VDP1_WIDE_FRAME_SIZE = SATURN_VDP1_WIDE_WIDTH * 256 * 2,
};

#ifdef SATURNLLR_GPU_VIDEO
enum { SATURN_VDP1_UPLOAD_PAGE = 4096, SATURN_VDP1_VRAM_PAGES = SATURN_VDP1_VRAM_SIZE / SATURN_VDP1_UPLOAD_PAGE };
struct SaturnGpuVideoOps;
#endif

/* What a title draws beside its game. A game sends its list and then has it drawn at the next picture, so there are up to
 * three lists that VDP1 may draw next, one that the title fills and one that is being drawn. */
enum { SATURN_ADDED_PENDING = 3, SATURN_ADDED_LISTS = SATURN_ADDED_PENDING + 2 };
typedef struct {
    SaturnAddedPolygon polygons[SATURN_ADDED_POLYGONS];
    SaturnAddedPlace places[SATURN_ADDED_PLACES];
    uint64_t number; /* Counted from 1. 0 for a list that is not there. */
    unsigned place_count;
    bool drawn;
} SaturnAddedList;
typedef struct {
    SaturnAddedList lists[SATURN_ADDED_LISTS];
    uint16_t place_at[SATURN_VDP1_VRAM_SIZE / 32]; /* By command: the place of the drawn list in front of it, counted from 1. */
    unsigned filling, drawing; /* drawing: counted from 1. 0 for none. */
    uint64_t numbers;
    SaturnAddedReport report;
} SaturnAddedDrawing;

typedef struct {
    uint8_t vram[SATURN_VDP1_VRAM_SIZE];
    SaturnAddedDrawing *added; /* NULL for a title that adds nothing. */
#ifdef SATURNLLR_GPU_VIDEO
    const struct SaturnGpuVideoOps *gpu;
    void *gpu_user;
    uint64_t vram_upload_pages[SATURN_VDP1_VRAM_PAGES / 64];
    uint64_t draw_retry_pages[SATURN_VDP1_VRAM_PAGES / 64];
    bool wide_viewport, draw_waiting_for_vram;
#else
    uint8_t framebuffer[2][SATURN_VDP1_FRAME_SIZE];
    uint8_t *wide_frames;
    bool wide_timing, margins_hidden; /* margins_hidden: from the current command. */
#endif
    uint16_t display_mode, frame_control, plot_trigger;
    uint16_t erase_data, erase_upper_left, erase_lower_right;
    uint16_t end_status, last_command, current_command;
    uint64_t draw_clock;
    uint32_t return_command;
    unsigned draw_buffer;
    int wide_native_width;
    bool manual_request, erase_after_field, drawing, in_call, wide_projected_x;
    bool wide_sprite_edges; /* Sprites that span the picture go on beside it, and nothing else shows there. */
    int local_x, local_y, system_right, system_bottom;
    int user_left, user_top, user_right, user_bottom;
    struct SaturnProfiler *profile;
} SaturnVdp1;

typedef enum { SATURN_VDP1_IDLE, SATURN_VDP1_DRAW_END, SATURN_VDP1_UNSUPPORTED } SaturnVdp1Result;

void saturn_vdp1_power_on(SaturnVdp1 *video);
bool saturn_vdp1_read(const SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t *value);
bool saturn_vdp1_write(SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks);
SaturnVdp1Result saturn_vdp1_advance(SaturnVdp1 *video, uint64_t clocks, bool new_field);
#ifdef SATURNLLR_GPU_VIDEO
void saturn_vdp1_mark_vram(SaturnVdp1 *video, unsigned offset, unsigned bytes);
#endif

#endif
