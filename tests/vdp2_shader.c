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
        !saturn_gpu_vdp2_encode(gpu, &video, commands, words, scale, 0, image, width, height * scale, margin, side_layers))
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

int main(void)
{
    if (!open_device())
        return SKIPPED;
    gpu = saturn_gpu_vdp2_create(device, SDL_GPU_SHADERFORMAT_DXIL, vdp2_dxil, sizeof(vdp2_dxil), "main");
    if (!gpu)
        return device_failed("VDP2 shader"), 1;
    const int failed = all_scenes();
    printf("%llu scenes, %llu with color calculation, %llu with color offsets: %llu of %llu dots differ\n",
           scenes, calculated, offset_scenes, differing, dots);
    saturn_gpu_vdp2_destroy(gpu);
    SDL_DestroyGPUDevice(device);
    SDL_Quit();
    return failed || !scenes || differing;
}
