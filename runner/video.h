#ifndef SATURNLLR_RUNNER_VIDEO_H
#define SATURNLLR_RUNNER_VIDEO_H

#include "saturnllr/machine.h"

enum { SATURN_RUNNER_MAX_RGB = (352 + 2 * SATURN_WIDE_MAX_MARGIN) * 240 * 3 };

#ifndef SATURNLLR_WIDE_SIDE_LAYERS
#define SATURNLLR_WIDE_SIDE_LAYERS 0x1f
#endif

/* The fit option opens the 3D playfield during rotation-background scenes.
 * Menus and flat screens retain their original presentation. */
static inline bool saturn_runner_video(const SaturnMachine *machine, uint8_t *rgb, size_t capacity,
                                       unsigned *width, unsigned *height, unsigned *native_width)
{
    const unsigned margin = saturn_machine_wide_margin(machine, native_width);
    if (margin)
        return saturn_machine_render_wide_frame(machine, margin, SATURNLLR_WIDE_SIDE_LAYERS,
                                                rgb, capacity, width, height);
    return saturn_machine_render_frame(machine, rgb, capacity, width, height);
}

#endif
