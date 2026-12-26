#ifndef SATURNLLR_RUNNER_VDP2_GPU_H
#define SATURNLLR_RUNNER_VDP2_GPU_H

#include <SDL3/SDL_gpu.h>

#include "../engine/vdp2.h"

typedef struct SaturnGpuVdp2 SaturnGpuVdp2;

SaturnGpuVdp2 *saturn_gpu_vdp2_create(SDL_GPUDevice *device, SDL_GPUShaderFormat format,
                                      const uint8_t *shader, size_t bytes, const char *entry);
void saturn_gpu_vdp2_destroy(SaturnGpuVdp2 *gpu);
/* Sprites are raw VDP1 words, at output resolution divided by sprite_scale. */
bool saturn_gpu_vdp2_encode(SaturnGpuVdp2 *gpu, const SaturnVdp2 *video, SDL_GPUCommandBuffer *commands,
                            SDL_GPUTexture *sprites, unsigned sprite_scale, unsigned sprite_offset,
                            SDL_GPUTexture *output,
                            unsigned width, unsigned height, unsigned margin, unsigned side_layers, bool fine_lines);
/* A number for everything that this field's backgrounds are made of, but for the contents of the video memories. touched: they changed
 * since the last upload. */
uint64_t saturn_gpu_vdp2_scene(SaturnGpuVdp2 *gpu, const SaturnVdp2 *video, unsigned margin, unsigned side_layers, bool *touched);
/* Acknowledge the memory uploads after submitting the encoded command buffer. */
void saturn_gpu_vdp2_submitted(SaturnGpuVdp2 *gpu, SaturnVdp2 *video);

#endif
