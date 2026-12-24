#ifndef SATURNLLR_VDP1_GPU_FRAME_H
#define SATURNLLR_VDP1_GPU_FRAME_H

#ifdef SATURNLLR_GPU_SHADER
typedef uint SaturnVdp1Word;
typedef int SaturnVdp1Signed;
#else
#include "vdp1.h"
typedef uint32_t SaturnVdp1Word;
typedef int32_t SaturnVdp1Signed;
#endif

#define SATURN_VDP1_GPU_COMMAND_SIZE 104
#define SATURN_VDP1_GPU_FLIP_X 1u
#define SATURN_VDP1_GPU_FLIP_Y 2u
#define SATURN_VDP1_GPU_TRANSPARENT 4u
#define SATURN_VDP1_GPU_END_CODES 8u
#define SATURN_VDP1_GPU_GOURAUD 16u
#define SATURN_VDP1_GPU_HIGH_SPEED_SHRINK 32u
#define SATURN_VDP1_GPU_ODD_TEXELS 64u
#define SATURN_VDP1_GPU_EDGE_LEFT 128u /* The first or last column goes on to the end of the margin. */
#define SATURN_VDP1_GPU_EDGE_RIGHT 256u
#define SATURN_VDP1_GPU_NO_MARGIN 512u /* Ends at the sides of the picture. */

typedef struct {
    SaturnVdp1Signed x[4], y[4];
    SaturnVdp1Word shade[4];
    SaturnVdp1Signed system_right, system_bottom, user_left, user_top, user_right, user_bottom;
    SaturnVdp1Word type, mode, color, texture_address;
    SaturnVdp1Word texture_width, texture_height, texture_format, flags;
} SaturnVdp1GpuCommand;

#ifndef SATURNLLR_GPU_SHADER
_Static_assert(sizeof(SaturnVdp1GpuCommand) == SATURN_VDP1_GPU_COMMAND_SIZE, "VDP1 shader command layout");

/* Translate the current draw list without issuing any pixel writes. The caller
   owns the destination array, and the VDP1 list terminates at its own END. */
SaturnVdp1Result saturn_vdp1_gpu_decode(SaturnVdp1 *video, SaturnVdp1GpuCommand *commands, unsigned capacity,
                                       unsigned *count);
#endif

#endif
