#include "gpu_video.h"

#include "saturn_video_shaders.h"
#include "vdp1_gpu.h"
#include "vdp2_gpu.h"
#include "video.h"
#include "../engine/video_gpu.h"
#include "saturnllr/perf.h"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FRAME_WIDTH = 512, FRAME_HEIGHT = 256, DRAW_CAPACITY = SATURN_VDP1_VRAM_SIZE / 32, DRAW_QUEUE = 6 };

typedef struct {
    SDL_GPUTransferBuffer *buffer;
    unsigned size;
} TextureTransfer;

struct SaturnGpuVideo {
    SDL_GPUDevice *device;
    SDL_Window *window;
    SaturnGpuVdp1 *vdp1;
    SaturnGpuVdp2 *vdp2;
    SDL_GPUTexture *sprite[2], *image;
    TextureTransfer download, upload;
    SaturnVdp1GpuCommand *draws;
    uint8_t *guest_frames;
    SDL_GPUFence *draw_queue[DRAW_QUEUE];
    unsigned scale, queue_head;
    bool ready[2], readable[2];
};

static SDL_GPUTexture *create_texture(SDL_GPUDevice *device, SDL_GPUTextureFormat format,
                                      SDL_GPUTextureUsageFlags usage, unsigned width, unsigned height)
{
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = format, .usage = usage,
        .width = width, .height = height, .layer_count_or_depth = 1, .num_levels = 1
    };
    return SDL_CreateGPUTexture(device, &info);
}

static void reset(void *user)
{
    SaturnGpuVideo *gpu = user;
    gpu->ready[0] = gpu->ready[1] = false;
    gpu->readable[0] = gpu->readable[1] = false;
}

static SDL_GPUCommandBuffer *begin_offscreen(SaturnGpuVideo *gpu)
{
    SDL_GPUFence **previous = &gpu->draw_queue[gpu->queue_head];
    if (*previous) {
        const bool ready = SDL_WaitForGPUFences(gpu->device, true, previous, 1);
        SDL_ReleaseGPUFence(gpu->device, *previous);
        *previous = NULL;
        if (!ready)
            return NULL;
    }
    return SDL_AcquireGPUCommandBuffer(gpu->device);
}

static bool submit_offscreen(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands)
{
    SDL_GPUFence *done = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!done)
        return false;
    gpu->draw_queue[gpu->queue_head] = done;
    gpu->queue_head = (gpu->queue_head + 1) % DRAW_QUEUE;
    return true;
}

static bool draw(SaturnGpuVideo *gpu, const SaturnVdp1 *video, unsigned buffer,
                 unsigned count, const SaturnVdp1Erase *erase)
{
    if (!count && !erase && gpu->ready[buffer])
        return true;
    const unsigned origin = SATURN_WIDE_MAX_MARGIN;
    const unsigned active_width = video ? (unsigned)video->wide_native_width : FRAME_WIDTH;
    const bool widescreen = video && video->wide_viewport;
    SaturnGpuVdp1Surface surface = {
        .width = SATURN_VDP1_WIDE_WIDTH * gpu->scale, .height = FRAME_HEIGHT * gpu->scale,
        .scale = gpu->scale, .origin = origin, .active_width = active_width,
        .clear = !gpu->ready[buffer], .widescreen = widescreen
    };
    if (erase) {
        surface.erase = true;
        surface.erase_left = (int)erase->left;
        surface.erase_top = (int)erase->top;
        surface.erase_right = (int)erase->right;
        surface.erase_bottom = (int)erase->bottom;
        surface.erase_color = erase->color;
    }
    SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
    if (!commands)
        return false;
    if (!saturn_gpu_vdp1_encode(gpu->vdp1, commands, gpu->sprite[buffer], &surface,
                               video ? video->vram : NULL, video ? video->vram_upload_pages : NULL,
                               gpu->draws, count)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!submit_offscreen(gpu, commands))
        return false;
    if (count)
        saturn_gpu_vdp1_submitted(gpu->vdp1);
    gpu->ready[buffer] = true;
    gpu->readable[buffer] = false;
    return true;
}

static SaturnVdp1Result plot(void *user, SaturnVdp1 *video)
{
    SaturnGpuVideo *gpu = user;
    unsigned count;
    const SaturnVdp1Result decoded = saturn_vdp1_gpu_decode(video, gpu->draws, DRAW_CAPACITY, &count);
    if (decoded == SATURN_VDP1_UNSUPPORTED)
        fprintf(stderr, "Unsupported VDP1 command at VRAM %05x\n", (unsigned)video->current_command * 8);
    if (decoded != SATURN_VDP1_DRAW_END)
        return decoded;
    if (!draw(gpu, video, video->draw_buffer, count, NULL)) {
        fprintf(stderr, "VDP1 GPU draw failed: %s\n", SDL_GetError());
        return SATURN_VDP1_UNSUPPORTED;
    }
    if (count)
        memset(video->vram_upload_pages, 0, sizeof(video->vram_upload_pages));
    return SATURN_VDP1_DRAW_END;
}

static bool erase(void *user, const SaturnVdp1 *video, unsigned buffer, const SaturnVdp1Erase *area)
{
    if (draw(user, video, buffer, 0, area))
        return true;
    fprintf(stderr, "VDP1 GPU erase failed: %s\n", SDL_GetError());
    return false;
}

static bool reserve_transfer(SaturnGpuVideo *gpu, TextureTransfer *transfer,
                             SDL_GPUTransferBufferUsage usage, unsigned size)
{
    if (size <= transfer->size)
        return true;
    const SDL_GPUTransferBufferCreateInfo info = {.usage = usage, .size = size};
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(gpu->device, &info);
    if (!buffer)
        return false;
    if (transfer->buffer)
        SDL_ReleaseGPUTransferBuffer(gpu->device, transfer->buffer);
    *transfer = (TextureTransfer){buffer, size};
    return true;
}

static unsigned transfer_pitch(unsigned width)
{
    /* SDL's D3D12 texture transfers prefer a 256-byte aligned row pitch. */
    return (width + 63u) & ~63u;
}

static const void *download_texture(SaturnGpuVideo *gpu, const SDL_GPUTextureRegion *region, unsigned pitch)
{
    if (!reserve_transfer(gpu, &gpu->download, SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, pitch * region->h * 4))
        return NULL;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!commands)
        return NULL;
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo to = {
        .transfer_buffer = gpu->download.buffer, .pixels_per_row = pitch, .rows_per_layer = region->h
    };
    SDL_DownloadFromGPUTexture(pass, region, &to);
    SDL_EndGPUCopyPass(pass);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence)
        return NULL;
    const bool ready = SDL_WaitForGPUFences(gpu->device, true, &fence, 1);
    SDL_ReleaseGPUFence(gpu->device, fence);
    return ready ? SDL_MapGPUTransferBuffer(gpu->device, gpu->download.buffer, false) : NULL;
}

static uint8_t *guest_frame(SaturnGpuVideo *gpu, unsigned buffer)
{
    if (!gpu->guest_frames)
        gpu->guest_frames = malloc(2 * SATURN_VDP1_FRAME_SIZE);
    if (!gpu->guest_frames) {
        SDL_OutOfMemory();
        return NULL;
    }
    return gpu->guest_frames + buffer * SATURN_VDP1_FRAME_SIZE;
}

static uint8_t *read_frame(SaturnGpuVideo *gpu, unsigned buffer)
{
    uint8_t *bytes = guest_frame(gpu, buffer);
    if (!bytes || gpu->readable[buffer])
        return bytes;
    if (!gpu->ready[buffer]) {
        memset(bytes, 0, SATURN_VDP1_FRAME_SIZE);
    } else {
        const unsigned scale = gpu->scale;
        const SDL_GPUTextureRegion region = {
            .texture = gpu->sprite[buffer], .x = SATURN_WIDE_MAX_MARGIN * scale,
            .w = FRAME_WIDTH * scale, .h = FRAME_HEIGHT * scale, .d = 1
        };
        const unsigned pitch = transfer_pitch(region.w);
        const uint32_t *pixels = download_texture(gpu, &region, pitch);
        if (!pixels)
            return NULL;
        for (unsigned y = 0; y < FRAME_HEIGHT; ++y) {
            const uint32_t *row = pixels + (y * scale + scale / 2) * pitch;
            uint8_t *dest = bytes + 2 * FRAME_WIDTH * y;
            for (unsigned x = 0; x < FRAME_WIDTH; ++x) {
                const uint32_t value = row[x * scale + scale / 2];
                dest[2 * x] = (uint8_t)(value >> 8);
                dest[2 * x + 1] = (uint8_t)value;
            }
        }
        SDL_UnmapGPUTransferBuffer(gpu->device, gpu->download.buffer);
    }
    gpu->readable[buffer] = true;
    return bytes;
}

static bool read_guest(void *user, unsigned buffer, unsigned offset, unsigned size, uint32_t *value)
{
    const uint8_t *frame = read_frame(user, buffer);
    if (!frame)
        return false;
    *value = 0;
    for (unsigned i = 0; i < size; ++i)
        *value = (*value << 8) | frame[offset + i];
    return true;
}

static bool write_guest(void *user, unsigned buffer, unsigned offset, unsigned size, uint32_t value)
{
    SaturnGpuVideo *gpu = user;
    if (!draw(gpu, NULL, buffer, 0, NULL))
        return false;
    uint8_t *frame = size == 1 || gpu->readable[buffer] ? read_frame(gpu, buffer) : NULL;
    if (size == 1 && !frame)
        return false;
    if (size == 1)
        value &= 0xffu;
    const unsigned scale = gpu->scale, first = offset / 2, words = (size + 1) / 2;
    const unsigned pitch = transfer_pitch(words * scale);
    if (!reserve_transfer(gpu, &gpu->upload, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, pitch * scale * 4))
        return false;
    uint32_t *transfer = SDL_MapGPUTransferBuffer(gpu->device, gpu->upload.buffer, true);
    if (!transfer)
        return false;
    for (unsigned i = 0; i < words; ++i) {
        uint32_t word;
        if (size == 1) {
            const unsigned other = frame[offset ^ 1u];
            word = offset & 1 ? (other << 8) | value : (value << 8) | other;
        } else {
            word = (value >> (16 * (words - i - 1))) & 0xffffu;
        }
        for (unsigned y = 0; y < scale; ++y)
            for (unsigned x = 0; x < scale; ++x)
                transfer[y * pitch + i * scale + x] = word;
    }
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->upload.buffer);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!commands)
        return false;
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo from = {
        .transfer_buffer = gpu->upload.buffer, .pixels_per_row = pitch, .rows_per_layer = scale
    };
    const SDL_GPUTextureRegion to = {
        .texture = gpu->sprite[buffer], .x = (SATURN_WIDE_MAX_MARGIN + first % FRAME_WIDTH) * scale,
        .y = first / FRAME_WIDTH * scale, .w = words * scale, .h = scale, .d = 1
    };
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(commands))
        return false;
    if (frame)
        for (unsigned i = 0; i < size; ++i)
            frame[offset + i] = (uint8_t)(value >> (8 * (size - i - 1)));
    return true;
}

static const uint8_t *framebuffers(void *user)
{
    SaturnGpuVideo *gpu = user;
    uint8_t *first = read_frame(gpu, 0);
    return first && read_frame(gpu, 1) ? first : NULL;
}

static bool compose(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, const SaturnVdp2 *video,
                    unsigned buffer, unsigned margin, unsigned side_layers, unsigned *width, unsigned *height)
{
    const unsigned native_width = video->tvmd & 1 ? 352 : 320;
    const unsigned native_height = video->tvmd & 0x10 ? 240 : 224;
    *width = (native_width + 2 * margin) * gpu->scale;
    *height = native_height * gpu->scale;
    const unsigned offset = (SATURN_WIDE_MAX_MARGIN - margin) * gpu->scale;
    return saturn_gpu_vdp2_encode(gpu->vdp2, video, commands, gpu->sprite[buffer], 1, offset,
                                 gpu->image, *width, *height, margin, side_layers);
}

static bool render_offscreen(SaturnGpuVideo *gpu, SaturnVdp2 *video, unsigned buffer,
                             unsigned margin, unsigned side_layers, unsigned *width, unsigned *height)
{
    if (!draw(gpu, NULL, buffer, 0, NULL))
        return false;
    SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
    if (!commands)
        return false;
    if (!compose(gpu, commands, video, buffer, margin, side_layers, width, height)) {
        SDL_CancelGPUCommandBuffer(commands);
        fprintf(stderr, "Saturn GPU composition failed: %s\n", SDL_GetError());
        return false;
    }
    if (!submit_offscreen(gpu, commands))
        return false;
    saturn_gpu_vdp2_submitted(gpu->vdp2, video);
    return true;
}

bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    unsigned buffer, native_width, width, height;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    const uint64_t start = saturn_perf_now();
    const bool ok = render_offscreen(gpu, video, buffer, margin, SATURNLLR_WIDE_SIDE_LAYERS, &width, &height);
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    return ok;
}

static bool capture(void *user, SaturnVdp2 *video, unsigned buffer, unsigned margin, unsigned side_layers,
                    uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    SaturnGpuVideo *gpu = user;
    if (!render_offscreen(gpu, video, buffer, margin, side_layers, width, height) ||
        (size_t)*width * *height * 3 > capacity)
        return false;
    const SDL_GPUTextureRegion region = {.texture = gpu->image, .w = *width, .h = *height, .d = 1};
    const unsigned pitch = transfer_pitch(*width);
    const uint8_t *pixels = download_texture(gpu, &region, pitch);
    if (!pixels)
        return false;
    for (unsigned y = 0; y < *height; ++y) {
        const uint8_t *source = pixels + y * pitch * 4;
        for (unsigned x = 0; x < *width; ++x, rgb += 3, source += 4)
            memcpy(rgb, source, 3);
    }
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->download.buffer);
    return true;
}

static const SaturnGpuVideoOps video_ops = {reset, plot, erase, read_guest, write_guest, framebuffers, capture};

typedef struct {
    SDL_GPUShaderFormat format;
    const char *entry;
    const uint8_t *sprite, *background;
    size_t sprite_bytes, background_bytes;
} VideoShaders;

static const VideoShaders shaders[] = {
#ifdef SATURN_VIDEO_DXIL
    {SDL_GPU_SHADERFORMAT_DXIL, "main", vdp1_dxil, vdp2_dxil, sizeof(vdp1_dxil), sizeof(vdp2_dxil)},
#endif
#ifdef SATURN_VIDEO_SPIRV
    {SDL_GPU_SHADERFORMAT_SPIRV, "main", vdp1_spirv, vdp2_spirv, sizeof(vdp1_spirv), sizeof(vdp2_spirv)},
#endif
#ifdef SATURN_VIDEO_MSL
    {SDL_GPU_SHADERFORMAT_MSL, "main0", vdp1_msl, vdp2_msl, sizeof(vdp1_msl), sizeof(vdp2_msl)},
#endif
};

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, unsigned scale, const char *driver)
{
    SDL_SetMainReady();
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
        return NULL;
    SaturnGpuVideo *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        SDL_OutOfMemory();
        return NULL;
    }
    gpu->scale = scale;
    SDL_GPUShaderFormat formats = 0;
    for (unsigned i = 0; i < SDL_arraysize(shaders); ++i)
        formats |= shaders[i].format;
    gpu->device = SDL_CreateGPUDevice(formats, false, driver);
    if (gpu->device) {
        const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(gpu->device);
        for (unsigned i = 0; i < SDL_arraysize(shaders); ++i) {
            const VideoShaders *code = &shaders[i];
            if (!(supported & code->format))
                continue;
            gpu->vdp1 = saturn_gpu_vdp1_create(gpu->device, code->format, code->sprite, code->sprite_bytes, code->entry);
            if (gpu->vdp1)
                gpu->vdp2 = saturn_gpu_vdp2_create(gpu->device, code->format, code->background, code->background_bytes, code->entry);
            break;
        }
    }
    if (gpu->vdp2) {
        for (unsigned i = 0; i < 2; ++i)
            gpu->sprite[i] = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R32_UINT,
                SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ,
                SATURN_VDP1_WIDE_WIDTH * scale, FRAME_HEIGHT * scale);
        gpu->image = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER,
            (352 + 2 * SATURN_WIDE_MAX_MARGIN) * scale, 240 * scale);
        gpu->draws = malloc(DRAW_CAPACITY * sizeof(*gpu->draws));
        if (!gpu->draws)
            SDL_OutOfMemory();
    }
    if (gpu->draws && gpu->image && gpu->sprite[0] && gpu->sprite[1]) {
        saturn_machine_set_gpu_video(machine, &video_ops, gpu);
        printf("video=gpu driver=%s scale=%u\n", SDL_GetGPUDeviceDriver(gpu->device), scale);
        return gpu;
    }
    fprintf(stderr, "Could not initialize Saturn GPU video: %s\n", SDL_GetError());
    saturn_gpu_video_close(gpu);
    return NULL;
}

const char *saturn_gpu_video_driver(const SaturnGpuVideo *gpu)
{
    return SDL_GetGPUDeviceDriver(gpu->device);
}

void saturn_gpu_video_close(SaturnGpuVideo *gpu)
{
    if (!gpu)
        return;
    saturn_gpu_video_detach(gpu);
    if (gpu->device) {
        for (unsigned i = 0; i < DRAW_QUEUE; ++i)
            if (gpu->draw_queue[i])
                SDL_ReleaseGPUFence(gpu->device, gpu->draw_queue[i]);
        if (gpu->download.buffer)
            SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->download.buffer);
        if (gpu->upload.buffer)
            SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->upload.buffer);
        if (gpu->image)
            SDL_ReleaseGPUTexture(gpu->device, gpu->image);
        for (unsigned i = 0; i < 2; ++i)
            if (gpu->sprite[i])
                SDL_ReleaseGPUTexture(gpu->device, gpu->sprite[i]);
        saturn_gpu_vdp2_destroy(gpu->vdp2);
        saturn_gpu_vdp1_destroy(gpu->vdp1);
        SDL_DestroyGPUDevice(gpu->device);
    }
    free(gpu->guest_frames);
    free(gpu->draws);
    free(gpu);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

bool saturn_gpu_video_attach(SaturnGpuVideo *gpu, SDL_Window *window)
{
    if (!SDL_ClaimWindowForGPUDevice(gpu->device, window))
        return false;
    gpu->window = window;
    if (SDL_WindowSupportsGPUPresentMode(gpu->device, window, SDL_GPU_PRESENTMODE_IMMEDIATE))
        return SDL_SetGPUSwapchainParameters(gpu->device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR,
                                            SDL_GPU_PRESENTMODE_IMMEDIATE);
    return true;
}

void saturn_gpu_video_detach(SaturnGpuVideo *gpu)
{
    if (gpu && gpu->window) {
        SDL_ReleaseWindowFromGPUDevice(gpu->device, gpu->window);
        gpu->window = NULL;
    }
}

bool saturn_gpu_video_present(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    unsigned buffer, native_width;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    if (!draw(gpu, NULL, buffer, 0, NULL))
        return false;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!commands)
        return false;
    SDL_GPUTexture *swapchain;
    unsigned screen_width, screen_height;
    uint64_t start = saturn_perf_now();
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(commands, gpu->window, &swapchain, &screen_width, &screen_height)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    saturn_machine_perf_frontend(machine, SATURN_PERF_PRESENT, saturn_perf_now() - start);
    if (!swapchain)
        return SDL_SubmitGPUCommandBuffer(commands);
    start = saturn_perf_now();
    unsigned width, height;
    if (!compose(gpu, commands, video, buffer, margin, SATURNLLR_WIDE_SIDE_LAYERS, &width, &height)) {
        /* A swapchain image has been acquired, so this buffer must be submitted. */
        SDL_SubmitGPUCommandBuffer(commands);
        return false;
    }
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    const unsigned ar_width = 4 * (native_width + margin * 2), ar_height = 3 * native_width;
    unsigned target_width = screen_width;
    unsigned target_height = (unsigned)((uint64_t)screen_width * ar_height / ar_width);
    if (target_height > screen_height) {
        target_height = screen_height;
        target_width = (unsigned)((uint64_t)screen_height * ar_width / ar_height);
    }
    const SDL_GPUBlitInfo blit = {
        .source = {.texture = gpu->image, .w = width, .h = height},
        .destination = {.texture = swapchain, .x = (screen_width - target_width) / 2,
                        .y = (screen_height - target_height) / 2,
                        .w = SDL_max(target_width, 1u), .h = SDL_max(target_height, 1u)},
        .load_op = SDL_GPU_LOADOP_CLEAR, .clear_color = {.a = 1}, .filter = SDL_GPU_FILTER_NEAREST
    };
    start = saturn_perf_now();
    SDL_BlitGPUTexture(commands, &blit);
    const bool ok = SDL_SubmitGPUCommandBuffer(commands);
    if (ok)
        saturn_gpu_vdp2_submitted(gpu->vdp2, video);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PRESENT, saturn_perf_now() - start);
    return ok;
}
