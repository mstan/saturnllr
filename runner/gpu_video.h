#ifndef SATURNLLR_RUNNER_GPU_VIDEO_H
#define SATURNLLR_RUNNER_GPU_VIDEO_H

#include "saturnllr/machine.h"

typedef struct SDL_Window SDL_Window;
typedef struct SaturnGpuVideo SaturnGpuVideo;

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, unsigned scale, const char *driver);
const char *saturn_gpu_video_driver(const SaturnGpuVideo *gpu);
void saturn_gpu_video_close(SaturnGpuVideo *gpu);
bool saturn_gpu_video_attach(SaturnGpuVideo *gpu, SDL_Window *window);
void saturn_gpu_video_detach(SaturnGpuVideo *gpu);
bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine);
bool saturn_gpu_video_present(SaturnGpuVideo *gpu, const SaturnMachine *machine);

#endif
