/* The software VDP1 renderer in a program whose engine draws on the GPU. */
#undef SATURNLLR_GPU_VIDEO
#define saturn_vdp1_power_on software_power_on
#define saturn_vdp1_read software_read
#define saturn_vdp1_write software_write
#define saturn_vdp1_advance software_advance
#include "../engine/vdp1.c"

#include "vdp1_software.h"

const uint8_t *software_vdp1_draw(const uint8_t *vram, uint16_t frame_control, unsigned native_width, bool sprite_edges,
                                  SaturnAddedDrawing *added, const uint8_t **margins)
{
    static SaturnVdp1 video;
    static uint8_t wide[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
    software_power_on(&video);
    video.frame_control = frame_control;
    memcpy(video.vram, vram, sizeof(video.vram));
    memset(video.framebuffer, 0, sizeof(video.framebuffer));
    memset(wide, 0, sizeof(wide));
    video.wide_frames = wide;
    video.wide_native_width = (int)native_width;
    video.wide_sprite_edges = sprite_edges;
    video.added = added;
    const SaturnAddedReport report = added ? added->report : (SaturnAddedReport){0};
    const bool drawn = software_write(&video, 0x05d00004, 2, 1, 0) &&
                       software_advance(&video, UINT64_C(1) << 50, false) == SATURN_VDP1_DRAW_END;
    if (added)
        added->report = report; /* The caller's own drawing counts. */
    if (!drawn)
        return NULL;
    *margins = wide + video.draw_buffer * SATURN_VDP1_WIDE_FRAME_SIZE;
    return video.framebuffer[video.draw_buffer];
}
