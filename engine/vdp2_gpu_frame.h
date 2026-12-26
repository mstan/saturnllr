#ifndef SATURNLLR_VDP2_GPU_FRAME_H
#define SATURNLLR_VDP2_GPU_FRAME_H

#ifdef SATURNLLR_GPU_SHADER
typedef uint SaturnGpuWord;
typedef int SaturnGpuSigned;
#else
#include "vdp2.h"
typedef uint32_t SaturnGpuWord;
typedef int32_t SaturnGpuSigned;
#endif

#define SATURN_GPU_VDP2_LAYERS 5
#define SATURN_GPU_ROTATION_LAYER 4
#define SATURN_GPU_VDP2_LINES 240
#define SATURN_GPU_LAYER_SIZE 192
#define SATURN_GPU_LINE_SIZE 24
#define SATURN_GPU_BACKDROP_SIZE 16
#define SATURN_GPU_HUD_REGIONS 8
#define SATURN_GPU_LAYERS_OFFSET 332
#define SATURN_GPU_LINES_OFFSET (SATURN_GPU_LAYERS_OFFSET + SATURN_GPU_VDP2_LAYERS * SATURN_GPU_LAYER_SIZE)
#define SATURN_GPU_BACKDROP_OFFSET (SATURN_GPU_LINES_OFFSET + SATURN_GPU_VDP2_LAYERS * SATURN_GPU_VDP2_LINES * SATURN_GPU_LINE_SIZE)
#define SATURN_GPU_COLOR_OFFSETS 7
#define SATURN_GPU_SPRITE_COLOR_OFFSET 6
#define SATURN_GPU_LAYER_BITMAP 1u
#define SATURN_GPU_LAYER_OPAQUE 2u
#define SATURN_GPU_LAYER_COLOR_COEFFICIENTS 4u /* The table is in the second half of the color memory. */
/* What the special priority and color calculation functions go by. */
#define SATURN_GPU_SPECIAL_PRIORITY 1u /* The character's or the bitmap's bit. */
#define SATURN_GPU_SPECIAL_COLOR 2u    /* The same for color calculation. */
#define SATURN_GPU_SPECIAL_DOT 4u      /* The dot's color code is in the special function code. */

typedef struct {
    SaturnGpuWord map[16];
    SaturnGpuWord base, width, height, cell_size;
    SaturnGpuWord name_bytes, pages_wide, pages_high, maps_wide;
    SaturnGpuWord palette, bits_per_pixel, color_mode, rank;
    SaturnGpuWord mix, screen_over, screen_over_name, pattern_control;
    SaturnGpuWord flags, mosaic_x, coefficient_bytes, coefficient_banks;
    SaturnGpuWord coefficient_mode, coefficient_offset;
    SaturnGpuSigned coefficient_dx;
    float scale_x, scale_y, translation_x, translation_y;
    SaturnGpuWord special, window; /* special: priority mode (1-0), color mode (3-2), a bitmap's bits (5-4), code (15-8). */
    SaturnGpuWord cell_scroll_table, cell_scroll_step, cell_scroll_delay; /* No step: no vertical cell scroll. */
} SaturnVdp2GpuLayer;

typedef struct {
    float x, y, step_x, step_y;
    SaturnGpuWord coefficient, transparent;
} SaturnVdp2GpuLine;

typedef struct {
    SaturnGpuWord back_color, line_color, horizontal[2]; /* Inclusive window limits, signed: right << 16 | left. */
} SaturnVdp2GpuBackdrop;

typedef struct {
    SaturnGpuWord top_left, bottom_right;
    SaturnGpuSigned offset;
} SaturnVdp2GpuHudRegion;

typedef struct {
    SaturnGpuWord top, bottom; /* Inclusive. The backdrop has the horizontal limits of each line. */
} SaturnVdp2GpuWindow;

typedef struct {
    SaturnGpuWord native_width, native_height, margin, side_layers; /* In display dots. */
    SaturnGpuWord enabled, black, sprites_enabled, color_ram_mode;
    SaturnGpuWord color_calculation, line_enabled, line_mix, sprite_control;
    SaturnGpuWord sprite_palette, high_resolution, shadow_control;
    SaturnGpuSigned color_offset[SATURN_GPU_COLOR_OFFSETS][3]; /* The scroll screens, the back screen, the sprites. */
    SaturnGpuWord sprite_priority[8], sprite_ratio[8]; /* Like a layer's mix, the top image's weight in 32nds. */
    SaturnGpuWord hud_layer, hud_count, hud_repeat; /* hud_repeat: the dots after which the layer shows the same again, or zero. */
    SaturnVdp2GpuHudRegion hud[SATURN_GPU_HUD_REGIONS];
    SaturnVdp2GpuWindow window[2];
} SaturnVdp2GpuRegisters;

typedef struct {
    SaturnVdp2GpuRegisters registers;
    SaturnVdp2GpuLayer layers[SATURN_GPU_VDP2_LAYERS];
    SaturnVdp2GpuLine lines[SATURN_GPU_VDP2_LAYERS * SATURN_GPU_VDP2_LINES];
    SaturnVdp2GpuBackdrop backdrop[SATURN_GPU_VDP2_LINES];
} SaturnVdp2GpuFrame;

#ifndef SATURNLLR_GPU_SHADER
_Static_assert(SATURN_GPU_HUD_REGIONS == SATURN_WIDE_HUD_REGIONS, "VDP2 HUD region count");
_Static_assert(sizeof(SaturnVdp2GpuRegisters) == SATURN_GPU_LAYERS_OFFSET, "VDP2 shader register layout");
_Static_assert(sizeof(SaturnVdp2GpuLayer) == SATURN_GPU_LAYER_SIZE, "VDP2 shader layer layout");
_Static_assert(sizeof(SaturnVdp2GpuLine) == SATURN_GPU_LINE_SIZE, "VDP2 shader line layout");
_Static_assert(sizeof(SaturnVdp2GpuBackdrop) == SATURN_GPU_BACKDROP_SIZE, "VDP2 shader backdrop layout");
_Static_assert(offsetof(SaturnVdp2GpuFrame, layers) == SATURN_GPU_LAYERS_OFFSET, "VDP2 shader layers offset");
_Static_assert(offsetof(SaturnVdp2GpuFrame, lines) == SATURN_GPU_LINES_OFFSET, "VDP2 shader lines offset");
_Static_assert(offsetof(SaturnVdp2GpuFrame, backdrop) == SATURN_GPU_BACKDROP_OFFSET, "VDP2 shader backdrop offset");

bool saturn_vdp2_gpu_prepare(const SaturnVdp2 *video, unsigned margin, unsigned side_layers,
                            SaturnVdp2GpuFrame *frame);
#endif

#endif
