#ifndef SATURNLLR_RUNNER_VIDEO_H
#define SATURNLLR_RUNNER_VIDEO_H

#include "saturnllr/machine.h"

enum { SATURN_RUNNER_MAX_RGB = (352 + 2 * SATURN_WIDE_MAX_MARGIN) * 240 * 3 };

#ifndef SATURNLLR_WIDE_SIDE_LAYERS
#define SATURNLLR_WIDE_SIDE_LAYERS 0x1f
#endif

/* The fit option opens the 3D playfield during rotation-background scenes.
 * Menus and flat screens retain their original presentation. */
static inline bool saturn_runner_video(const SaturnMachine *machine, unsigned target_width,
                                       unsigned target_height, uint8_t *rgb, size_t capacity,
                                       unsigned *width, unsigned *height, unsigned *native_width)
{
    uint16_t tvmd, background;
    saturn_machine_peek_vdp2_register(machine, 0x000, &tvmd);
    saturn_machine_peek_vdp2_register(machine, 0x020, &background);
    *native_width = tvmd & 1 ? 352 : 320;
    if (target_height && (background & 0x10)) {
        const uint64_t fitted = (uint64_t)*native_width * target_width * 3 / (UINT64_C(4) * target_height);
        if (fitted > *native_width + 1) {
            const uint64_t extra = (fitted - *native_width) / 2;
            const unsigned margin = extra < SATURN_WIDE_MAX_MARGIN ? (unsigned)extra : SATURN_WIDE_MAX_MARGIN;
            return saturn_machine_render_wide_frame(machine, margin, SATURNLLR_WIDE_SIDE_LAYERS,
                                                    rgb, capacity, width, height);
        }
    }
    return saturn_machine_render_frame(machine, rgb, capacity, width, height);
}

#endif
