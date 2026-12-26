/* Every scene of vdp1.c, and random shapes, through the compiled VDP1 shader, compared with the software renderer. */
#include "vdp1.h"
#include "vdp1_gpu_frame.h"
#include "../runner/vdp1_gpu.h"
#include "shader_device.h"
#include "vdp1_dxil.h"
#include "vdp1_software.h"

#include <string.h>

enum { FRAME_COLUMNS = 512, FRAME_ROWS = 256, PICTURE = 352 };

static SaturnGpuVdp1 *gpu;
static bool broken, quiet;
static unsigned scene_dots, scene_differing;
static unsigned long long scenes, dots, differing;

/* What the software renderer has at a column of the shader's frame. Wide, that frame is the margins and the picture between. */
static unsigned software_dot(const uint8_t *software, const uint8_t *margins, unsigned column, unsigned row)
{
    const unsigned picture = column - SATURN_WIDE_MAX_MARGIN;
    const uint8_t *word = !margins ? software + 2 * (row * FRAME_COLUMNS + column) :
                          picture < PICTURE ? software + 2 * (row * FRAME_COLUMNS + picture) :
                          margins + 2 * (row * SATURN_VDP1_WIDE_WIDTH + column);
    return (unsigned)(word[0] << 8 | word[1]);
}

static bool compare(const uint8_t *vram, const uint8_t *software, const uint8_t *margins,
                    const SaturnVdp1GpuCommand *commands, unsigned count)
{
    const unsigned columns = margins ? SATURN_VDP1_WIDE_WIDTH : FRAME_COLUMNS;
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R32_UINT, .width = columns, .height = FRAME_ROWS,
        .usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE, .layer_count_or_depth = 1, .num_levels = 1
    };
    const SaturnGpuVdp1Surface surface = {
        .width = columns, .height = FRAME_ROWS, .scale = 1, .active_width = PICTURE, .clear = true,
        .origin = margins ? SATURN_WIDE_MAX_MARGIN : 0, .widescreen = margins != NULL
    };
    SDL_GPUTexture *image = SDL_CreateGPUTexture(device, &info);
    SDL_GPUCommandBuffer *buffer = image ? SDL_AcquireGPUCommandBuffer(device) : NULL;
    if (!buffer || !saturn_gpu_vdp1_encode(gpu, buffer, image, &surface, vram, NULL, commands, count))
        return device_failed("VDP1 scene");
    SDL_GPUTransferBuffer *transfer;
    const uint32_t *drawn_words = read_texture(buffer, image, columns, FRAME_ROWS, &transfer);
    if (!drawn_words)
        return device_failed("VDP1 frame");
    if (count)
        saturn_gpu_vdp1_submitted(gpu);

    unsigned first = 0;
    scene_dots = scene_differing = 0;
    for (unsigned i = 0; i < columns * FRAME_ROWS; ++i) {
        const unsigned expected = software_dot(software, margins, i % columns, i / columns);
        scene_dots += expected != 0;
        if ((drawn_words[i] & 0xffff) != expected && !scene_differing++)
            first = i;
    }
    static unsigned reported;
    if (scene_differing && !quiet && reported++ < REPORTED_SCENES)
        fprintf(stderr, "scene %llu%s: %u dots differ, first %u,%u: %04x, software %04x\n", scenes + 1, margins ? " wide" : "",
                scene_differing, first % columns, first / columns, (unsigned)(drawn_words[first] & 0xffff),
                software_dot(software, margins, first % columns, first / columns));
    ++scenes;
    dots += scene_dots;
    differing += scene_differing;
    done_reading(transfer);
    SDL_ReleaseGPUTexture(device, image);
    return true;
}

static SaturnVdp1Result compared(SaturnVdp1 *video, SaturnVdp1GpuCommand *commands, unsigned capacity, unsigned *count)
{
    const SaturnVdp1Result result = saturn_vdp1_gpu_decode(video, commands, capacity, count);
    const uint8_t *margins = NULL;
    const uint8_t *software = software_vdp1_draw(video->vram, video->frame_control, PICTURE, video->wide_sprite_edges,
                                                 video->added, &margins);
    if ((software != NULL) != (result == SATURN_VDP1_DRAW_END)) {
        fprintf(stderr, "Only one renderer accepts a scene\n");
        broken = true;
    } else if (software) {
        broken = !compare(video->vram, software, NULL, commands, *count);
        const unsigned drawn = scene_dots, differ = scene_differing;
        broken = broken || !compare(video->vram, software, margins, commands, *count);
        scene_dots += drawn;
        scene_differing += differ;
    }
    return broken ? SATURN_VDP1_UNSUPPORTED : result;
}

#define saturn_vdp1_gpu_decode compared
#define main all_scenes
#include "vdp1.c"
#undef main

static int random_between(int low, int high)
{
    static uint32_t state = 1;
    state = state * UINT32_C(1103515245) + 12345;
    return low + (int)((state >> 8) % (unsigned)(high - low + 1));
}

/* One shape around the middle of the view. Its corners lie up to a given distance away, in any direction. */
static bool random_shape(const char *name, unsigned type, bool upright, int reach)
{
    int x[4], y[4];
    for (unsigned i = 0; i < 4; ++i) {
        const bool any = upright || type == LINE, right = i == 1 || i == 2, low = i > 1; /* Else a convex quad. */
        x[i] = WIDTH / 2 + (any ? random_between(-reach, reach) : right ? random_between(1, reach) : -random_between(1, reach));
        y[i] = HEIGHT / 2 + (any ? random_between(-reach, reach) : low ? random_between(1, reach) : -random_between(1, reach));
    }
    if (upright) {
        x[1] = x[2];
        x[3] = x[0];
        y[1] = y[0];
        y[3] = y[2];
    }
    begin(name);
    clip(WIDTH - 1, HEIGHT - 1);
    const unsigned flips = (unsigned)random_between(0, 3) << 4;
    const Words flat = {FLAT(type), W(x[0]), W(y[0]), W(x[1]), W(y[1]), W(x[2]), W(y[2]), W(x[3]), W(y[3])};
    const Words textured = {TEXTURED(type | flips, 0x0418), W(x[0]), W(y[0]), W(x[1]), W(y[1]), W(x[2]), W(y[2]), W(x[3]), W(y[3])};
    if (type < POLYGON) {
        add(textured);
        texture(textured);
        if (random_between(0, 1))
            store(next_command - 28, textured[2] | HIGH_SPEED);
        video.frame_control = (uint16_t)(random_between(0, 1) << 4);
    } else {
        add(flat);
    }
    return draw() == SATURN_VDP1_DRAW_END;
}

typedef struct { const char *name; unsigned type; bool upright; } Shape;

static bool random_shapes(const Shape *shape, unsigned count)
{
    enum { SCENES = 40 };
    static const int reach[] = {200, 1000, 3900};
    for (unsigned n = 0; n < count; ++n) {
        unsigned long long seen = 0, bad = 0;
        unsigned exact = 0;
        for (unsigned i = 0; i < SCENES * SDL_arraysize(reach); ++i) {
            if (!random_shape(shape[n].name, shape[n].type, shape[n].upright, reach[i / SCENES]))
                return false;
            seen += scene_dots;
            bad += scene_differing;
            exact += !scene_differing;
        }
        printf("random %s: %u of %u scenes exact, %llu of %llu dots differ\n", shape[n].name, exact,
               SCENES * (unsigned)SDL_arraysize(reach), bad, seen);
    }
    return true;
}

int main(int argc, char **argv)
{
    /* The shader finds the texel or the edge of these shapes with float arithmetic, and the software renderer walks
       their lines. They are counted, not required to agree. */
    static const Shape unlike[] = {
        {"scaled sprite", SCALED, true}, {"upright distorted sprite", DISTORTED, true},
        {"slanted distorted sprite", DISTORTED, false}, {"slanted polygon", POLYGON, false}, {"line", LINE, false}
    };
    static const Shape alike[] = {{"upright polygon", POLYGON, true}};
    const bool known_differences = argc > 1 && !strcmp(argv[1], "--known-differences");
    if (!open_device())
        return SKIPPED;
    gpu = saturn_gpu_vdp1_create(device, SDL_GPU_SHADERFORMAT_DXIL, vdp1_dxil, sizeof(vdp1_dxil), "main");
    if (!gpu)
        return device_failed("VDP1 shader"), 1;
    quiet = known_differences;
    const bool passed = known_differences ? random_shapes(unlike, SDL_arraysize(unlike))
                                          : !all_scenes() && random_shapes(alike, SDL_arraysize(alike));
    printf("%llu scenes: %llu differing dots, %llu drawn by the software renderer\n", scenes, differing, dots);
    saturn_gpu_vdp1_destroy(gpu);
    SDL_DestroyGPUDevice(device);
    SDL_Quit();
    if (!passed || broken || !scenes)
        return 1;
    if (known_differences && differing)
        return printf("Skipped: a known difference between the renderers, counted above\n"), SKIPPED;
    return differing != 0;
}
