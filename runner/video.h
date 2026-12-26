#ifndef SATURNLLR_RUNNER_VIDEO_H
#define SATURNLLR_RUNNER_VIDEO_H

#include "saturnllr/machine.h"

/* A high-resolution picture has two columns for each normal-resolution dot. */
enum {
    SATURN_RUNNER_MAX_WIDTH = 352 + 2 * SATURN_WIDE_MAX_MARGIN, SATURN_RUNNER_MAX_HEIGHT = 240,
    SATURN_RUNNER_MAX_RGB = 2 * SATURN_RUNNER_MAX_WIDTH * SATURN_RUNNER_MAX_HEIGHT * 3
};

enum { SATURN_RUNNER_MAX_SCALE = 8 };

/* The smallest scale that gives a screen of this height a picture pixel for each of its own. */
static inline unsigned saturn_runner_scale_for(unsigned screen_height)
{
    const unsigned scale = (screen_height + 223) / 224;
    return scale < 1 ? 1 : scale > SATURN_RUNNER_MAX_SCALE ? SATURN_RUNNER_MAX_SCALE : scale;
}

/* The GPU draws a normal-resolution dot scale pixels wide and high. High resolution needs two. */
static inline unsigned saturn_runner_high_scale(unsigned scale)
{
    return scale < 2 ? 2 : scale;
}

static inline size_t saturn_runner_capture_bytes(unsigned scale)
{
    const size_t largest = saturn_runner_high_scale(scale);
    return largest * largest * SATURN_RUNNER_MAX_WIDTH * SATURN_RUNNER_MAX_HEIGHT * 3;
}

#ifndef SATURNLLR_WIDE_SIDE_LAYERS
#define SATURNLLR_WIDE_SIDE_LAYERS 0x1f
#endif

/* The fit option opens the playfield in the scenes a title names, or else in rotation-background scenes.
 * Menus and flat screens retain their original presentation.
 * native_width receives the columns of the picture without its margins. */
static inline bool saturn_runner_video(const SaturnMachine *machine, uint8_t *rgb, size_t capacity,
                                       unsigned *width, unsigned *height, unsigned *native_width)
{
    const unsigned margin = saturn_machine_wide_margin(machine, native_width);
    if (!(margin ? saturn_machine_render_wide_frame(machine, margin,
                                                    saturn_machine_wide_side_layers(machine, SATURNLLR_WIDE_SIDE_LAYERS),
                                                    rgb, capacity, width, height)
                 : saturn_machine_render_frame(machine, rgb, capacity, width, height)))
        return false;
    *native_width = *width * *native_width / (*native_width + 2 * margin);
    return true;
}

#endif
