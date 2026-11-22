#ifndef SATURNLLR_RUNNER_VDP1_GPU_H
#define SATURNLLR_RUNNER_VDP1_GPU_H

#include <SDL3/SDL_gpu.h>

#include "../engine/vdp1_gpu_frame.h"

typedef struct SaturnGpuVdp1 SaturnGpuVdp1;

typedef struct {
    unsigned width, height, scale, origin, active_width;
    int erase_left, erase_top, erase_right, erase_bottom;
    uint16_t erase_color;
    bool clear, erase, widescreen;
} SaturnGpuVdp1Surface;

SaturnGpuVdp1 *saturn_gpu_vdp1_create(SDL_GPUDevice *device, SDL_GPUShaderFormat format,
                                      const uint8_t *shader, size_t bytes, const char *entry);
void saturn_gpu_vdp1_destroy(SaturnGpuVdp1 *gpu);

/* Dirty VRAM pages refer to the last successfully submitted plot. Supply NULL
   for a standalone snapshot. The texture retains earlier draws and erases. */
bool saturn_gpu_vdp1_encode(SaturnGpuVdp1 *gpu, SDL_GPUCommandBuffer *command_buffer,
                            SDL_GPUTexture *output, const SaturnGpuVdp1Surface *surface,
                            const uint8_t *vram, const uint64_t *dirty_pages,
                            const SaturnVdp1GpuCommand *commands, unsigned count);
/* Commit the cached VRAM only after a nonempty draw has been submitted. */
void saturn_gpu_vdp1_submitted(SaturnGpuVdp1 *gpu);

#endif
