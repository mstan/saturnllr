/* Every scene of vdp2.c through the compiled VDP2 shader, compared with the software renderer dot by dot. */
#include "vdp1.h"
#include "vdp2.h"
#include "vdp2_gpu_frame.h"
#include "../runner/vdp2_gpu.h"
#include "shader_device.h"
#include "vdp2_dxil.h"

#include <string.h>

static SaturnGpuVdp2 *gpu;
static unsigned long long scenes, calculated, offset_scenes, dots, differing;

static SDL_GPUTexture *sprite_words(SDL_GPUCommandBuffer *commands, const uint8_t *sprites, const uint8_t *wide_sprites,
                                    unsigned columns, unsigned height, unsigned margin)
{
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R32_UINT, .width = columns, .height = height,
        .usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ, .layer_count_or_depth = 1, .num_levels = 1
    };
    const SDL_GPUTransferBufferCreateInfo buffer = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = columns * height * 4};
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &info);
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(device, &buffer);
    uint32_t *texel = texture && upload ? SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    if (!texel)
        return NULL;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned column = 0; column < columns; ++column) {
            const int x = (int)column - (int)margin;
            const uint8_t *word = NULL;
            if ((x < 0 || column >= columns - margin) && wide_sprites)
                word = wide_sprites + (y * SATURN_VDP1_WIDE_WIDTH + (unsigned)(x + SATURN_WIDE_MAX_MARGIN)) * 2;
            else if (x >= 0 && x < 512)
                word = sprites + (y * 512 + (unsigned)x) * 2;
            *texel++ = word ? (uint32_t)(word[0] << 8 | word[1]) : 0;
        }
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo from = {.transfer_buffer = upload, .pixels_per_row = columns, .rows_per_layer = height};
    const SDL_GPUTextureRegion to = {.texture = texture, .w = columns, .h = height, .d = 1};
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    return texture;
}

static bool compare(const SaturnVdp2 *source, const uint8_t *sprites, const uint8_t *wide_sprites, unsigned margin,
                    unsigned side_layers, const uint8_t *software, unsigned width, unsigned height)
{
    static SaturnVdp2 video;
    video = *source;
    /* The scenes write to VRAM directly, so nothing may count as uploaded. */
    memset(video.vram_upload_pages, 0xff, sizeof(video.vram_upload_pages));
    video.cram_upload_needed = true;

    /* The runner composes a high-resolution picture at twice the height, to keep its shape. */
    const unsigned scale = saturn_vdp2_high_resolution(source) ? 2 : 1;
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, .width = width, .height = height * scale,
        .usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .layer_count_or_depth = 1, .num_levels = 1
    };
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands)
        return device_failed("Command buffer");
    SDL_GPUTexture *image = SDL_CreateGPUTexture(device, &info);
    SDL_GPUTexture *words = sprite_words(commands, sprites, wide_sprites, width / scale, height, margin);
    if (!image || !words ||
        !saturn_gpu_vdp2_encode(gpu, &video, commands, words, scale, 0, image, width, height * scale, margin, side_layers, false))
        return device_failed("VDP2 scene");
    SDL_GPUTransferBuffer *transfer;
    const uint8_t *shown_bytes = read_texture(commands, image, width, height * scale, &transfer);
    if (!shown_bytes)
        return device_failed("VDP2 picture");
    saturn_gpu_vdp2_submitted(gpu, &video);

    unsigned bad = 0, first = 0;
    for (unsigned i = 0; i < width * height * scale; ++i) {
        const uint8_t *expected = software + (i / width / scale * width + i % width) * 3;
        if (memcmp(shown_bytes + i * 4, expected, 3) && !bad++)
            first = i;
    }
    ++scenes;
    calculated += (source->registers[0x0ec / 2] & 0x7f) != 0;
    offset_scenes += source->registers[0x110 / 2] != 0;
    dots += width * height * scale;
    differing += bad;
    static unsigned reported;
    if (bad && reported++ < REPORTED_SCENES) {
        const uint8_t *expected = software + (first / width / scale * width + first % width) * 3, *got = shown_bytes + first * 4;
        fprintf(stderr, "scene %llu (TVMD=%04x BGON=%04x SPCTL=%04x CCCTL=%04x CLOFEN=%04x): %u dots differ, first %u,%u: "
                "%02x%02x%02x, software %02x%02x%02x\n", scenes, source->tvmd, source->registers[0x020 / 2],
                source->registers[0x0e0 / 2], source->registers[0x0ec / 2], source->registers[0x110 / 2], bad,
                first % width, first / width, got[0], got[1], got[2], expected[0], expected[1], expected[2]);
    }
    done_reading(transfer);
    SDL_ReleaseGPUTexture(device, words);
    SDL_ReleaseGPUTexture(device, image);
    return true;
}

static bool compared_wide(const SaturnVdp2 *video, const uint8_t *sprites, const uint8_t *wide_sprites, unsigned margin,
                          unsigned side_layers, uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    return saturn_vdp2_render_wide(video, sprites, wide_sprites, margin, side_layers, rgb, capacity, width, height) &&
           compare(video, sprites, wide_sprites, margin, side_layers, rgb, *width, *height);
}

static bool compared(const SaturnVdp2 *video, const uint8_t *sprites, uint8_t *rgb, size_t capacity,
                     unsigned *width, unsigned *height)
{
    return compared_wide(video, sprites, NULL, 0, 0, rgb, capacity, width, height);
}

#define saturn_vdp2_render_wide compared_wide
#define saturn_vdp2_render compared
#define main all_scenes
#include "vdp2.c"
#undef main

/* The current scene at twice the size with the lines between the console's. The caller frees it with done_reading. */
static const uint8_t *fine_picture(bool fine, SDL_GPUTransferBuffer **transfer, SDL_GPUTexture *textures[2])
{
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, .width = 2 * WIDTH, .height = 2 * HEIGHT,
        .usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .layer_count_or_depth = 1, .num_levels = 1
    };
    memset(video.vram_upload_pages, 0xff, sizeof(video.vram_upload_pages));
    video.cram_upload_needed = true;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    textures[0] = commands ? SDL_CreateGPUTexture(device, &info) : NULL;
    textures[1] = commands ? sprite_words(commands, sprites, NULL, WIDTH, HEIGHT, 0) : NULL;
    if (!textures[0] || !textures[1] ||
        !saturn_gpu_vdp2_encode(gpu, &video, commands, textures[1], 2, 0, textures[0], 2 * WIDTH, 2 * HEIGHT, 0, 0, fine))
        return NULL;
    const uint8_t *picture = read_texture(commands, textures[0], 2 * WIDTH, 2 * HEIGHT, transfer);
    if (picture)
        saturn_gpu_vdp2_submitted(gpu, &video);
    return picture;
}

static void done_with_picture(SDL_GPUTransferBuffer *transfer, SDL_GPUTexture *textures[2])
{
    done_reading(transfer);
    SDL_ReleaseGPUTexture(device, textures[0]);
    SDL_ReleaseGPUTexture(device, textures[1]);
}

static uint32_t fine_dot(const uint8_t *picture, unsigned x, unsigned y)
{
    const uint8_t *dot = picture + (y * 2 * WIDTH + x) * 4;
    return dot[0] | (uint32_t)dot[1] << 8 | (uint32_t)dot[2] << 16;
}

enum { SPLIT = 100, ONE = 0x10000, PARAMETERS = 0x78000 };

/* A turned rotation screen at twice the size is the console's picture of the screen at half the steps. */
static int fine_rotation(void)
{
    static const Register registers[] = {
        {0x010, 0xffff}, {0x020, 0x1010}, {0x02a, 0x1200}, {0x0bc, PARAMETERS >> 17},
        {0x0be, PARAMETERS >> 1 & 0xffff}, {0x0f8, 0}, {0x0fc, 7}
    };
    CHECK(high_scene(0x8000) && set_all(registers, sizeof(registers)));
    for (unsigned y = 0; y < 256; ++y)
        for (unsigned x = 0; x < 512; ++x)
            video.vram[y * 512 + x] = (uint8_t)(x + 5 * y);
    static const unsigned identity[] = {0x1c, 0x2c, 0x4c, 0x50};
    for (unsigned i = 0; i < sizeof(identity) / sizeof(*identity); ++i)
        CHECK(store(PARAMETERS + identity[i], 4, ONE));
    static const struct { unsigned offset; int step; } steps[] = {
        {0x0c, -ONE / 4}, {0x10, ONE * 3 / 4}, {0x14, ONE * 3 / 4}, {0x18, ONE / 4}
    };
    CHECK(store(PARAMETERS, 4, 70 * ONE) && store(PARAMETERS + 4, 4, 9 * ONE));
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i)
        CHECK(store(PARAMETERS + steps[i].offset, 4, (uint32_t)steps[i].step));
    SDL_GPUTransferBuffer *transfer;
    SDL_GPUTexture *textures[2];
    const uint8_t *picture = fine_picture(true, &transfer, textures);
    CHECK(picture);
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i)
        CHECK(store(PARAMETERS + steps[i].offset, 4, (uint32_t)(steps[i].step / 2)));
    unsigned width, height, bad = 0;
    CHECK(saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height) && width == WIDTH);
    for (unsigned y = 0; y < HEIGHT; ++y)
        for (unsigned x = 0; x < WIDTH; ++x)
            bad += fine_dot(picture, x, y) != shown(WIDTH, x, y);
    done_with_picture(transfer, textures);
    CHECK(!bad);
    return 0;
}

/* Lines shifted half a dot each, with a split: rows between lines go on the way the lines went, never across the split. */
static int fine_line_scroll(void)
{
    CHECK(high_scene(0x8000));
    for (unsigned y = 0; y < HEIGHT; ++y)
        CHECK(store(LINES + 4 * y, 4, y * (ONE / 2) + (y >= SPLIT ? 57 * ONE : 0)));
    CHECK(set(0x09a, 2) && set(0x0a0, LINES >> 17) && set(0x0a2, LINES >> 1 & 0xffff));
    for (unsigned fine = 0; fine < 2; ++fine) {
        SDL_GPUTransferBuffer *transfer;
        SDL_GPUTexture *textures[2];
        const uint8_t *picture = fine_picture(fine != 0, &transfer, textures);
        CHECK(picture);
        unsigned bad = 0;
        for (unsigned y = 0; y < 2 * HEIGHT; ++y) {
            const unsigned quarters = (y / 2) * 2 + (fine ? y & 1 : 0) + (y / 2 >= SPLIT ? 57 * 4 : 0) + 3 * 4;
            for (unsigned x = 0; x < 2 * WIDTH; ++x)
                bad += fine_dot(picture, x, y) != pen_color(bitmap_pen((quarters + 2 * x) / 4, y / 2));
        }
        done_with_picture(transfer, textures);
        CHECK(!bad);
    }
    return 0;
}

/* The slanted edge of a line window has a step for every row, too. */
static int fine_window(void)
{
    CHECK(high_scene(0x8000) && set(0x0c6, 0x1ff) && set(0x0d0, 2));
    for (unsigned y = 0; y < HEIGHT; ++y)
        CHECK(store(LINES + 4 * y, 4, 2 * (y + 10) << 16 | 2 * (300 - y / 2 * 2)));
    CHECK(set(0x0d8, 0x8000 | LINES >> 17) && set(0x0da, LINES >> 1 & 0xffff));
    SDL_GPUTransferBuffer *transfer;
    SDL_GPUTexture *textures[2];
    const uint8_t *picture = fine_picture(true, &transfer, textures);
    CHECK(picture);
    unsigned bad = 0;
    for (unsigned y = 0; y < 200; ++y)
        for (unsigned x = 0; x < 200; ++x)
            bad += (fine_dot(picture, x, y) == rgb555(BACK_COLOR)) != (x >= y + 20);
    done_with_picture(transfer, textures);
    CHECK(!bad);
    return 0;
}

int main(void)
{
    if (!open_device())
        return SKIPPED;
    gpu = saturn_gpu_vdp2_create(device, SDL_GPU_SHADERFORMAT_DXIL, vdp2_dxil, sizeof(vdp2_dxil), "main");
    if (!gpu)
        return device_failed("VDP2 shader"), 1;
    const int failed = all_scenes() || fine_rotation() || fine_line_scroll() || fine_window();
    printf("%llu scenes, %llu with color calculation, %llu with color offsets: %llu of %llu dots differ\n",
           scenes, calculated, offset_scenes, differing, dots);
    saturn_gpu_vdp2_destroy(gpu);
    SDL_DestroyGPUDevice(device);
    SDL_Quit();
    return failed || !scenes || differing;
}
