#ifndef SATURNLLR_RUNNER_GPU_VIDEO_H
#define SATURNLLR_RUNNER_GPU_VIDEO_H

#include "saturnllr/machine.h"

typedef struct SDL_Window SDL_Window;
typedef struct SaturnGpuVideo SaturnGpuVideo;

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, unsigned scale, unsigned samples,
                                      bool interpolation, const char *driver);
unsigned saturn_gpu_sample_grid(unsigned samples);
const char *saturn_gpu_video_driver(const SaturnGpuVideo *gpu);
void saturn_gpu_video_close(SaturnGpuVideo *gpu);
bool saturn_gpu_video_attach(SaturnGpuVideo *gpu, SDL_Window *window);
void saturn_gpu_video_detach(SaturnGpuVideo *gpu);
bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_present(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_prepare_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_present_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine, float phase, bool hidden);
void saturn_gpu_video_motion_counts(const SaturnGpuVideo *gpu, uint64_t *output, uint64_t *interpolated);

#endif
