#ifndef SATURNLLR_VIDEO_GPU_H
#define SATURNLLR_VIDEO_GPU_H

#include "vdp1.h"
#include "vdp2.h"

typedef struct {
    unsigned left, top, right, bottom;
    uint16_t color;
} SaturnVdp1Erase;

typedef struct SaturnGpuVideoOps {
    void (*reset)(void *user);
    SaturnVdp1Result (*plot)(void *user, SaturnVdp1 *video);
    bool (*erase)(void *user, const SaturnVdp1 *video, unsigned buffer, const SaturnVdp1Erase *area);
    bool (*read)(void *user, unsigned buffer, unsigned offset, unsigned size, uint32_t *value);
    bool (*write)(void *user, unsigned buffer, unsigned offset, unsigned size, uint32_t value);
    const uint8_t *(*framebuffers)(void *user);
    bool (*restore)(void *user, const uint8_t *framebuffers);
    bool (*capture)(void *user, SaturnVdp2 *video, unsigned buffer, unsigned margin, unsigned side_layers,
                    uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height);
} SaturnGpuVideoOps;

void saturn_machine_set_gpu_video(SaturnMachine *machine, const SaturnGpuVideoOps *ops, void *user);
SaturnVdp2 *saturn_machine_gpu_backgrounds(const SaturnMachine *machine, unsigned *buffer);

#endif
