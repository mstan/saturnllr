/* The window scaler of the GPU presenter against the one in C. */
#include "present_scale.h"
#include "shader_device.h"
#include "present_dxil.h"

#include <stdlib.h>

enum { WIDTH = 416, HEIGHT = 224 };

static uint8_t rgb[WIDTH * HEIGHT * 3];
static uint32_t dots[WIDTH * HEIGHT];

static SDL_GPUTexture *texture(unsigned width, unsigned height, SDL_GPUTextureUsageFlags usage)
{
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, .width = width, .height = height,
        .usage = usage | SDL_GPU_TEXTUREUSAGE_SAMPLER, .layer_count_or_depth = 1, .num_levels = 1
    };
    return SDL_CreateGPUTexture(device, &info);
}

static bool compare(SDL_GPUComputePipeline *pipeline, SaturnPresentScale *scale, unsigned width, unsigned height)
{
    const SDL_GPUTransferBufferCreateInfo buffer = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = sizeof(dots)};
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(device, &buffer), *transfer;
    SDL_GPUTexture *source = texture(WIDTH, HEIGHT, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ);
    SDL_GPUTexture *output = texture(width, height, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    void *staged = upload && source && output ? SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    uint8_t *expected = malloc((size_t)width * height * 3);
    if (!staged || !expected || !saturn_present_scale(scale, rgb, WIDTH, HEIGHT, expected, width * 3, width, height))
        return device_failed("Present scene");
    SDL_memcpy(staged, dots, sizeof(dots));
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo from = {.transfer_buffer = upload, .pixels_per_row = WIDTH, .rows_per_layer = HEIGHT};
    const SDL_GPUTextureRegion to = {.texture = source, .w = WIDTH, .h = HEIGHT, .d = 1};
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    const uint32_t params[] = {WIDTH, HEIGHT, width, height};
    SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
    const SDL_GPUStorageTextureReadWriteBinding target = {.texture = output};
    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(commands, &target, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, pipeline);
    SDL_BindGPUComputeStorageTextures(pass, 0, &source, 1);
    SDL_DispatchGPUCompute(pass, (width + 7) / 8, (height + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    const uint8_t *shown = read_texture(commands, output, width, height, &transfer);
    if (!shown)
        return device_failed("Present picture");
    unsigned bad = 0;
    for (unsigned i = 0; i < width * height * 3; ++i)
        bad += abs(shown[i / 3 * 4 + i % 3] - expected[i]) > 1;
    done_reading(transfer);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    SDL_ReleaseGPUTexture(device, source);
    SDL_ReleaseGPUTexture(device, output);
    free(expected);
    printf("%ux%u: %u of %u values differ by more than one step\n", width, height, bad, width * height * 3);
    return !bad;
}

int main(void)
{
    if (!open_device())
        return SKIPPED;
    const SDL_GPUComputePipelineCreateInfo info = {
        .code_size = sizeof(present_dxil), .code = present_dxil, .entrypoint = "main", .format = SDL_GPU_SHADERFORMAT_DXIL,
        .num_readonly_storage_textures = 1, .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
        .threadcount_x = 8, .threadcount_y = 8, .threadcount_z = 1
    };
    SDL_GPUComputePipeline *pipeline = SDL_CreateGPUComputePipeline(device, &info);
    if (!pipeline)
        return device_failed("Present shader"), 1;
    unsigned seed = 7;
    for (unsigned i = 0; i < WIDTH * HEIGHT; ++i) {
        dots[i] = 0;
        for (unsigned part = 0; part < 3; ++part) {
            rgb[i * 3 + part] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
            dots[i] |= (uint32_t)rgb[i * 3 + part] << (8 * part);
        }
    }
    static const unsigned sizes[][2] = {{1920, 1080}, {1707, 960}, {832, 448}, {300, 170}, {417, 223}, {3440, 1440}};
    SaturnPresentScale scale = {0};
    bool ok = true;
    for (unsigned i = 0; i < SDL_arraysize(sizes); ++i)
        ok = compare(pipeline, &scale, sizes[i][0], sizes[i][1]) && ok;
    saturn_present_scale_free(&scale);
    SDL_ReleaseGPUComputePipeline(device, pipeline);
    SDL_DestroyGPUDevice(device);
    SDL_Quit();
    return !ok;
}
