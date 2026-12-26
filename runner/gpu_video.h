#ifndef SATURNLLR_RUNNER_GPU_VIDEO_H
#define SATURNLLR_RUNNER_GPU_VIDEO_H

#include "saturnllr/machine.h"

typedef struct SDL_Window SDL_Window;
typedef struct SaturnGpuVideo SaturnGpuVideo;

typedef struct {
    unsigned scale;         /* Picture pixels to a normal-resolution dot, each way. */
    unsigned samples;       /* Averaged into each of those pixels. */
    bool interpolation;     /* Make frames between the pictures that the game draws. */
    bool fine_lines;        /* Follow the background screens between the console's lines. */
    bool hard_scaling;      /* Repeat picture pixels to fill the window instead of keeping dots even. */
    const char *driver;     /* NULL: the platform's. */
} SaturnGpuVideoOptions;

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, const SaturnGpuVideoOptions *options);
unsigned saturn_gpu_sample_grid(unsigned samples);
/* In pixels, or zero without a display. */
unsigned saturn_gpu_video_display_height(void);
const char *saturn_gpu_video_driver(const SaturnGpuVideo *gpu);
void saturn_gpu_video_close(SaturnGpuVideo *gpu);
bool saturn_gpu_video_attach(SaturnGpuVideo *gpu, SDL_Window *window);
void saturn_gpu_video_detach(SaturnGpuVideo *gpu);
bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_present(SaturnGpuVideo *gpu, const SaturnMachine *machine);
/* What a window of this size would show, as 24-bit pixels. After saturn_gpu_video_prepare_motion: in the middle of that field. */
bool saturn_gpu_video_capture_window(SaturnGpuVideo *gpu, const SaturnMachine *machine, uint8_t *rgb,
                                     unsigned width, unsigned height);
/* Take in the next field, and then show what the output has at each phase of it (motion_pace.h). pictures: fields that had something new. */
bool saturn_gpu_video_prepare_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_present_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine, float phase, bool hidden);
void saturn_gpu_video_motion_counts(const SaturnGpuVideo *gpu, uint64_t *output, uint64_t *interpolated, uint64_t *pictures);

#endif
