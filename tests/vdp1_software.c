/* The software VDP1 renderer in a program whose engine draws on the GPU. */
#undef SATURNLLR_GPU_VIDEO
#define saturn_vdp1_power_on software_power_on
#define saturn_vdp1_read software_read
#define saturn_vdp1_write software_write
#define saturn_vdp1_advance software_advance
#include "../engine/vdp1.c"

#include "vdp1_software.h"

const uint8_t *software_vdp1_draw(const uint8_t *vram, uint16_t frame_control)
{
    static SaturnVdp1 video;
    software_power_on(&video);
    video.frame_control = frame_control;
    memcpy(video.vram, vram, sizeof(video.vram));
    memset(video.framebuffer, 0, sizeof(video.framebuffer));
    if (!software_write(&video, 0x05d00004, 2, 1, 0) ||
        software_advance(&video, UINT64_C(1) << 50, false) != SATURN_VDP1_DRAW_END)
        return NULL;
    return video.framebuffer[video.draw_buffer];
}
