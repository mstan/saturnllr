/* What frame interpolation shows between two pictures, whose middle is known. */
#include "shader_device.h"
#include "cut_dxil.h"
#include "interpolate_dxil.h"
#include "motion_dxil.h"
#include "reduce_dxil.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { SCALE = 2, WIDTH = 416 * SCALE, HEIGHT = 224 * SCALE, BLOCK = 8 * SCALE, REDUCE = 0, MOTION, CUT, INTERPOLATE, PASSES };
enum { HUD_LEFT = 16 * SCALE, HUD_TOP = 8 * SCALE, HUD_RIGHT = 80 * SCALE, HUD_BOTTOM = 24 * SCALE };

static uint32_t pictures[2][WIDTH * HEIGHT], expected[WIDTH * HEIGHT];
static SDL_GPUComputePipeline *pipelines[PASSES];

static SDL_GPUTexture *texture(SDL_GPUTextureFormat format, unsigned width, unsigned height)
{
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = format, .width = width, .height = height, .layer_count_or_depth = 1, .num_levels = 1,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE
    };
    return SDL_CreateGPUTexture(device, &info);
}

static bool run(SDL_GPUCommandBuffer *commands, unsigned pipeline, SDL_GPUTexture *const *sources, unsigned count, SDL_GPUTexture *target,
                const void *params, unsigned width, unsigned height)
{
    SDL_PushGPUComputeUniformData(commands, 0, params, 16);
    const SDL_GPUStorageTextureReadWriteBinding binding = {.texture = target};
    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(commands, &binding, 1, NULL, 0);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, pipelines[pipeline]);
    SDL_BindGPUComputeStorageTextures(pass, 0, sources, count);
    SDL_DispatchGPUCompute(pass, (width + 7) / 8, (height + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

/* Smooth hills in every color: something to recognize at any place. */
static uint32_t landscape(double x, double y, unsigned seed)
{
    uint32_t color = 0xff000000;
    for (unsigned part = 0; part < 3; ++part) {
        double value = 0;
        for (unsigned wave = 0; wave < 4; ++wave) {
            const double a = 0.021 * (wave + 1) + 0.013 * ((seed + part) % 5), b = 0.017 * (wave + 2) + 0.009 * ((seed + wave) % 3);
            value += SDL_sin(a * x / SCALE * 1.7 + seed * 1.3 + wave) * SDL_cos(b * y / SCALE * 1.9 + seed * 0.7 + part);
        }
        color |= (uint32_t)(128 + value * 30) << (8 * part);
    }
    return color;
}

/* The landscape moved by so many pixels, with an unmoving display on it, and one object of a plain color that goes its own way. */
static void draw(uint32_t *picture, double dx, double dy, double object, unsigned seed)
{
    for (int y = 0; y < HEIGHT; ++y) {
        for (int x = 0; x < WIDTH; ++x) {
            uint32_t *dot = &picture[y * WIDTH + x];
            *dot = landscape(x - dx, y - dy, seed);
            const double left = x - (300 * SCALE + object);
            if (left >= 0 && left < 32 * SCALE && y >= 100 * SCALE && y < 132 * SCALE)
                *dot = ((int)left / (4 * SCALE) + y / (4 * SCALE)) & 1 ? 0xff20e0f0 : 0xff1020c0;
            if (x >= HUD_LEFT && x < HUD_RIGHT && y >= HUD_TOP && y < HUD_BOTTOM)
                *dot = (x / (3 * SCALE) + y / (5 * SCALE)) & 1 ? 0xffffffff : 0xff000000;
        }
    }
}

/* The share of dots that are more than so many steps from the expected picture. */
static double wrong(const uint32_t *shown, unsigned steps, bool display)
{
    unsigned count = 0, bad = 0;
    for (int y = 0; y < HEIGHT; ++y) {
        for (int x = 0; x < WIDTH; ++x) {
            const bool inside = x >= HUD_LEFT && x < HUD_RIGHT && y >= HUD_TOP && y < HUD_BOTTOM;
            const bool edge = x < 32 * SCALE || x >= WIDTH - 32 * SCALE || y < 24 * SCALE || y >= HEIGHT - 24 * SCALE;
            if (display ? !inside : edge)
                continue;
            ++count;
            unsigned off = 0;
            for (unsigned part = 0; part < 3; ++part) {
                const int difference = (int)(shown[y * WIDTH + x] >> (8 * part) & 255) - (int)(expected[y * WIDTH + x] >> (8 * part) & 255);
                off |= (unsigned)abs(difference) > steps;
            }
            bad += off;
        }
    }
    return (double)bad / count;
}

static bool check(const char *name, float time, double most_wrong)
{
    const SDL_GPUTransferBufferCreateInfo buffer = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = sizeof(pictures)};
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(device, &buffer), *transfer;
    void *staged = upload ? SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    SDL_GPUTexture *full[2], *small[2];
    for (unsigned i = 0; i < 2; ++i) {
        full[i] = texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, WIDTH, HEIGHT);
        small[i] = texture(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, WIDTH / (4 * SCALE), HEIGHT / (4 * SCALE));
    }
    SDL_GPUTexture *vectors = texture(SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, WIDTH / BLOCK, HEIGHT / BLOCK);
    SDL_GPUTexture *cut = texture(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
    SDL_GPUTexture *image = texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, WIDTH, HEIGHT);
    if (!staged || !full[0] || !full[1] || !small[0] || !small[1] || !vectors || !cut || !image)
        return device_failed("Motion scene");
    memcpy(staged, pictures, sizeof(pictures));
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    for (unsigned i = 0; i < 2; ++i) {
        const SDL_GPUTextureTransferInfo from = {.transfer_buffer = upload, .offset = i * sizeof(pictures[0]), .pixels_per_row = WIDTH,
                                                 .rows_per_layer = HEIGHT};
        const SDL_GPUTextureRegion to = {.texture = full[i], .w = WIDTH, .h = HEIGHT, .d = 1};
        SDL_UploadToGPUTexture(copy, &from, &to, false);
    }
    SDL_EndGPUCopyPass(copy);
    const uint32_t sizes[] = {WIDTH, HEIGHT, SCALE, BLOCK};
    const struct { uint32_t width, height, block; float time; } between = {WIDTH, HEIGHT, BLOCK, time};
    bool ok = true;
    for (unsigned i = 0; i < 2; ++i)
        ok = ok && run(commands, REDUCE, &full[i], 1, small[i], sizes, WIDTH / (4 * SCALE), HEIGHT / (4 * SCALE));
    SDL_GPUTexture *all[] = {full[0], full[1], small[0], small[1]}, *compared[] = {small[0], small[1], vectors},
                   *mixed[] = {full[0], full[1], vectors, cut};
    ok = ok && run(commands, MOTION, all, 4, vectors, sizes, WIDTH / BLOCK, HEIGHT / BLOCK) &&
         run(commands, CUT, compared, 3, cut, sizes, 1, 1) && run(commands, INTERPOLATE, mixed, 4, image, &between, WIDTH, HEIGHT);
    const uint32_t *shown = ok ? read_texture(commands, image, WIDTH, HEIGHT, &transfer) : NULL;
    if (!shown)
        return device_failed("Motion picture");
    const double picture = wrong(shown, 16, false), display = wrong(shown, 1, true);
    done_reading(transfer);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    SDL_GPUTexture *used[] = {full[0], full[1], small[0], small[1], vectors, cut, image};
    for (unsigned i = 0; i < SDL_arraysize(used); ++i)
        SDL_ReleaseGPUTexture(device, used[i]);
    printf("%s at %.2f: %.2f%% of the picture and %.2f%% of the display are wrong\n", name, time, 100 * picture, 100 * display);
    return picture <= most_wrong && display == 0;
}

/* From dx,dy and an object going its own way: at every time the picture is that far on. */
static bool moves(const char *name, double dx, double dy, double object, double most_wrong)
{
    draw(pictures[0], 0, 0, 0, 1);
    draw(pictures[1], dx, dy, object, 1);
    bool ok = true;
    static const float times[] = {0.25f, 0.5f, 0.75f};
    for (unsigned i = 0; i < SDL_arraysize(times); ++i) {
        draw(expected, dx * times[i], dy * times[i], object * times[i], 1);
        ok = check(name, times[i], most_wrong) && ok;
    }
    return ok;
}

int main(void)
{
    if (!open_device())
        return SKIPPED;
    static const struct { const uint8_t *code; size_t bytes; unsigned sources; } shaders[PASSES] = {
        [REDUCE] = {reduce_dxil, sizeof(reduce_dxil), 1}, [MOTION] = {motion_dxil, sizeof(motion_dxil), 4},
        [CUT] = {cut_dxil, sizeof(cut_dxil), 3}, [INTERPOLATE] = {interpolate_dxil, sizeof(interpolate_dxil), 4}
    };
    for (unsigned i = 0; i < PASSES; ++i) {
        const SDL_GPUComputePipelineCreateInfo info = {
            .code_size = shaders[i].bytes, .code = shaders[i].code, .entrypoint = "main", .format = SDL_GPU_SHADERFORMAT_DXIL,
            .num_readonly_storage_textures = shaders[i].sources, .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
            .threadcount_x = 8, .threadcount_y = 8, .threadcount_z = 1
        };
        if (!(pipelines[i] = SDL_CreateGPUComputePipeline(device, &info)))
            return device_failed("Motion shader"), 1;
    }
    bool ok = moves("still", 0, 0, 0, 0);
    ok = moves("slow", 4 * SCALE, 0, 0, 0.02) && ok;
    ok = moves("flight", 24 * SCALE, -8 * SCALE, 0, 0.03) && ok;
    ok = moves("object", 6 * SCALE, 0, -20 * SCALE, 0.04) && ok;

    /* Another scene: the old one stays until the new one is there. */
    draw(pictures[0], 0, 0, 0, 1);
    draw(pictures[1], 0, 0, 0, 9);
    memcpy(expected, pictures[0], sizeof(expected));
    ok = check("cut", 0.25f, 0) && check("cut", 0.75f, 0) && ok;

    for (unsigned i = 0; i < PASSES; ++i)
        SDL_ReleaseGPUComputePipeline(device, pipelines[i]);
    SDL_DestroyGPUDevice(device);
    SDL_Quit();
    return !ok;
}
