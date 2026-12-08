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

enum { FRAME_WIDTH = 512, FRAME_HEIGHT = 256, DRAW_CAPACITY = SATURN_VDP1_VRAM_SIZE / 32, DRAW_QUEUE = 6,
       MOTION_BLOCK = 8 };
enum { RESOLVE, MOTION, INTERPOLATE, POST_PASSES };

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
    SDL_GPUComputePipeline *post[POST_PASSES];
    SDL_GPUTexture *resolved, *history[2], *vectors, *interpolated;
    TextureTransfer download, upload;
    SaturnVdp1GpuCommand *draws;
    uint8_t *guest_frames;
    SDL_GPUFence *draw_queue[DRAW_QUEUE];
    uint64_t presents, interpolated_presents;
    unsigned scale, grid, samples, queue_head, history_index, history_width, history_height;
    bool ready[2], readable[2], valid_motion;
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
    gpu->history_width = 0;
    gpu->valid_motion = false;
}

unsigned saturn_gpu_sample_grid(unsigned samples)
{
    return samples >= 8 ? 4 : samples >= 2 ? 2 : 1;
}

static bool post_pass(SDL_GPUCommandBuffer *commands, SDL_GPUComputePipeline *pipeline,
                      SDL_GPUTexture *const *sources, unsigned count, SDL_GPUTexture *destination,
                      const void *uniforms, unsigned width, unsigned height)
{
    SDL_PushGPUComputeUniformData(commands, 0, uniforms, 16);
    const SDL_GPUStorageTextureReadWriteBinding target = {.texture = destination, .cycle = true};
    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(commands, &target, 1, NULL, 0);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, pipeline);
    SDL_BindGPUComputeStorageTextures(pass, 0, sources, count);
    SDL_DispatchGPUCompute(pass, (width + 7) / 8, (height + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    return true;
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

static bool upload_frame(SaturnGpuVideo *gpu, unsigned buffer, const uint8_t *frame)
{
    const unsigned scale = gpu->scale, width = SATURN_VDP1_WIDE_WIDTH * scale;
    const unsigned pitch = transfer_pitch(width);
    uint8_t *mirror = guest_frame(gpu, buffer);
    if (!mirror || !reserve_transfer(gpu, &gpu->upload, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                     pitch * FRAME_HEIGHT * scale * 4))
        return false;
    uint32_t *transfer = SDL_MapGPUTransferBuffer(gpu->device, gpu->upload.buffer, true);
    if (!transfer)
        return false;
    memset(transfer, 0, pitch * FRAME_HEIGHT * scale * 4);
    for (unsigned y = 0; y < FRAME_HEIGHT; ++y) {
        for (unsigned oy = 0; oy < scale; ++oy) {
            uint32_t *row = transfer + (y * scale + oy) * pitch;
            for (unsigned x = 0; x < FRAME_WIDTH; ++x) {
                const unsigned pixel = 2 * (FRAME_WIDTH * y + x);
                const uint32_t word = (uint32_t)frame[pixel] << 8 | frame[pixel + 1];
                for (unsigned ox = 0; ox < scale; ++ox)
                    row[SATURN_WIDE_MAX_MARGIN * scale + x * scale + ox] = word;
            }
        }
    }
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->upload.buffer);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!commands)
        return false;
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureTransferInfo from = {
        .transfer_buffer = gpu->upload.buffer, .pixels_per_row = pitch, .rows_per_layer = FRAME_HEIGHT * scale
    };
    const SDL_GPUTextureRegion to = {
        .texture = gpu->sprite[buffer], .w = width, .h = FRAME_HEIGHT * scale, .d = 1
    };
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(commands))
        return false;
    memcpy(mirror, frame, SATURN_VDP1_FRAME_SIZE);
    gpu->ready[buffer] = gpu->readable[buffer] = true;
    return true;
}

static bool restore_framebuffers(void *user, const uint8_t *frames)
{
    SaturnGpuVideo *gpu = user;
    /* The loaded frames replace both rasters and anything derived from them. */
    reset(gpu);
    for (unsigned buffer = 0; buffer < 2; ++buffer)
        if (!upload_frame(gpu, buffer, frames + buffer * SATURN_VDP1_FRAME_SIZE))
            return false;
    return true;
}

static bool compose(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, const SaturnVdp2 *video,
                    unsigned buffer, unsigned margin, unsigned side_layers, SDL_GPUTexture *resolve,
                    unsigned *width, unsigned *height)
{
    const unsigned native_width = video->tvmd & 1 ? 352 : 320;
    const unsigned native_height = video->tvmd & 0x10 ? 240 : 224;
    *width = (native_width + 2 * margin) * gpu->scale;
    *height = native_height * gpu->scale;
    const unsigned offset = (SATURN_WIDE_MAX_MARGIN - margin) * gpu->scale;
    if (!saturn_gpu_vdp2_encode(gpu->vdp2, video, commands, gpu->sprite[buffer], 1, offset,
                                gpu->image, *width, *height, margin, side_layers))
        return false;
    if (!resolve)
        return true;
    *width /= gpu->grid;
    *height /= gpu->grid;
    const uint32_t params[] = {*width, *height, gpu->grid, gpu->samples};
    return post_pass(commands, gpu->post[RESOLVE], &gpu->image, 1, resolve, params, *width, *height);
}

static bool render_offscreen(SaturnGpuVideo *gpu, SaturnVdp2 *video, unsigned buffer,
                             unsigned margin, unsigned side_layers, unsigned *width, unsigned *height,
                             bool motion)
{
    if (!draw(gpu, NULL, buffer, 0, NULL))
        return false;
    SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
    if (!commands)
        return false;
    SDL_GPUTexture *resolve = motion ? gpu->history[gpu->history_index ^ 1] : gpu->resolved;
    if (!compose(gpu, commands, video, buffer, margin, side_layers, resolve, width, height)) {
        SDL_CancelGPUCommandBuffer(commands);
        fprintf(stderr, "Saturn GPU composition failed: %s\n", SDL_GetError());
        return false;
    }
    if (motion) {
        const unsigned scale = gpu->scale / gpu->grid;
        const unsigned block = MOTION_BLOCK * scale;
        gpu->valid_motion = *width == gpu->history_width && *height == gpu->history_height;
        if (gpu->valid_motion) {
            SDL_GPUTexture *sources[] = {gpu->history[gpu->history_index], resolve};
            const uint32_t params[] = {*width, *height, scale, block};
            if (!post_pass(commands, gpu->post[MOTION], sources, 2, gpu->vectors, params,
                           (*width + block - 1) / block, (*height + block - 1) / block)) {
                SDL_CancelGPUCommandBuffer(commands);
                return false;
            }
        }
        gpu->history_index ^= 1;
        gpu->history_width = *width;
        gpu->history_height = *height;
    }
    if (!submit_offscreen(gpu, commands))
        return false;
    saturn_gpu_vdp2_submitted(gpu->vdp2, video);
    return true;
}

static bool render_field(SaturnGpuVideo *gpu, const SaturnMachine *machine, bool motion)
{
    unsigned buffer, native_width, width, height;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    const uint64_t start = saturn_perf_now();
    const bool ok = render_offscreen(gpu, video, buffer, margin, SATURNLLR_WIDE_SIDE_LAYERS, &width, &height, motion);
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    return ok;
}

bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    return render_field(gpu, machine, false);
}

bool saturn_gpu_video_prepare_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    return render_field(gpu, machine, true);
}

static bool capture(void *user, SaturnVdp2 *video, unsigned buffer, unsigned margin, unsigned side_layers,
                    uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    SaturnGpuVideo *gpu = user;
    if (!render_offscreen(gpu, video, buffer, margin, side_layers, width, height, false) ||
        (size_t)*width * *height * 3 > capacity)
        return false;
    const SDL_GPUTextureRegion region = {
        .texture = gpu->resolved ? gpu->resolved : gpu->image, .w = *width, .h = *height, .d = 1
    };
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

static const SaturnGpuVideoOps video_ops = {reset, plot, erase, read_guest, write_guest, framebuffers,
                                            restore_framebuffers, capture};

typedef struct {
    SDL_GPUShaderFormat format;
    const char *entry;
    const uint8_t *sprite, *background;
    size_t sprite_bytes, background_bytes;
    const uint8_t *post[POST_PASSES];
    size_t post_bytes[POST_PASSES];
} VideoShaders;

#define VIDEO_SHADERS(format, entry) "main" entry, vdp1_##format, vdp2_##format, \
    sizeof(vdp1_##format), sizeof(vdp2_##format), \
    {resolve_##format, motion_##format, interpolate_##format}, \
    {sizeof(resolve_##format), sizeof(motion_##format), sizeof(interpolate_##format)}
static const VideoShaders shaders[] = {
#ifdef SATURN_VIDEO_DXIL
    {SDL_GPU_SHADERFORMAT_DXIL, VIDEO_SHADERS(dxil, "")},
#endif
#ifdef SATURN_VIDEO_SPIRV
    {SDL_GPU_SHADERFORMAT_SPIRV, VIDEO_SHADERS(spirv, "")},
#endif
#ifdef SATURN_VIDEO_MSL
    {SDL_GPU_SHADERFORMAT_MSL, VIDEO_SHADERS(msl, "0")},
#endif
};
#undef VIDEO_SHADERS

static bool create_post(SaturnGpuVideo *gpu, const VideoShaders *code, unsigned scale, bool motion)
{
    if (gpu->samples == 1 && !motion)
        return true;
    for (unsigned pass = 0; pass < (motion ? POST_PASSES : 1); ++pass) {
        const SDL_GPUComputePipelineCreateInfo info = {
            .code = code->post[pass], .code_size = code->post_bytes[pass],
            .entrypoint = code->entry, .format = code->format, .num_readonly_storage_textures = pass + 1,
            .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
            .threadcount_x = 8, .threadcount_y = 8, .threadcount_z = 1
        };
        gpu->post[pass] = SDL_CreateGPUComputePipeline(gpu->device, &info);
        if (!gpu->post[pass])
            return false;
    }
    const SDL_GPUTextureUsageFlags usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ |
        SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    const unsigned wide = 352 + 2 * SATURN_WIDE_MAX_MARGIN;
    if (gpu->samples > 1) {
        gpu->resolved = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, wide * scale, 240 * scale);
        if (!gpu->resolved)
            return false;
    }
    if (!motion)
        return true;
    for (unsigned i = 0; i < 2; ++i)
        gpu->history[i] = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, wide * scale, 240 * scale);
    gpu->interpolated = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, wide * scale, 240 * scale);
    gpu->vectors = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, usage,
                                  (wide + MOTION_BLOCK - 1) / MOTION_BLOCK, (240 + MOTION_BLOCK - 1) / MOTION_BLOCK);
    return gpu->history[0] && gpu->history[1] && gpu->interpolated && gpu->vectors;
}

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, unsigned scale, unsigned samples,
                                      bool motion, const char *driver)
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
    gpu->grid = saturn_gpu_sample_grid(samples);
    gpu->samples = samples;
    gpu->scale = scale * gpu->grid;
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
            if (gpu->vdp2 && !create_post(gpu, code, scale, motion))
                goto failed;
            break;
        }
    }
    if (gpu->vdp2) {
        for (unsigned i = 0; i < 2; ++i)
            gpu->sprite[i] = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R32_UINT,
                SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ,
                SATURN_VDP1_WIDE_WIDTH * gpu->scale, FRAME_HEIGHT * gpu->scale);
        gpu->image = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER |
            (gpu->post[RESOLVE] ? SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ : 0),
            (352 + 2 * SATURN_WIDE_MAX_MARGIN) * gpu->scale, 240 * gpu->scale);
        gpu->draws = malloc(DRAW_CAPACITY * sizeof(*gpu->draws));
        if (!gpu->draws)
            SDL_OutOfMemory();
    }
    if (gpu->draws && gpu->image && gpu->sprite[0] && gpu->sprite[1]) {
        saturn_machine_set_gpu_video(machine, &video_ops, gpu);
        printf("video=gpu driver=%s scale=%u samples=%u raster=%u\n", SDL_GetGPUDeviceDriver(gpu->device),
               scale, samples, gpu->scale);
        return gpu;
    }
failed:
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
        SDL_GPUTexture *post_images[] = {gpu->resolved, gpu->history[0], gpu->history[1], gpu->vectors, gpu->interpolated};
        for (unsigned i = 0; i < SDL_arraysize(post_images); ++i)
            if (post_images[i])
                SDL_ReleaseGPUTexture(gpu->device, post_images[i]);
        for (unsigned pass = 0; pass < POST_PASSES; ++pass)
            if (gpu->post[pass])
                SDL_ReleaseGPUComputePipeline(gpu->device, gpu->post[pass]);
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

static void blit_image(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *image, SDL_GPUTexture *swapchain,
                       unsigned width, unsigned height, unsigned screen_width, unsigned screen_height,
                       unsigned native_width, unsigned margin)
{
    const unsigned ar_width = 4 * (native_width + margin * 2), ar_height = 3 * native_width;
    unsigned target_width = screen_width;
    unsigned target_height = (unsigned)((uint64_t)screen_width * ar_height / ar_width);
    if (target_height > screen_height) {
        target_height = screen_height;
        target_width = (unsigned)((uint64_t)screen_height * ar_width / ar_height);
    }
    const SDL_GPUBlitInfo blit = {
        .source = {.texture = image, .w = width, .h = height},
        .destination = {.texture = swapchain, .x = (screen_width - target_width) / 2,
                        .y = (screen_height - target_height) / 2,
                        .w = SDL_max(target_width, 1u), .h = SDL_max(target_height, 1u)},
        .load_op = SDL_GPU_LOADOP_CLEAR, .clear_color = {.a = 1}, .filter = SDL_GPU_FILTER_NEAREST
    };
    SDL_BlitGPUTexture(commands, &blit);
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
    if (!compose(gpu, commands, video, buffer, margin, SATURNLLR_WIDE_SIDE_LAYERS, gpu->resolved, &width, &height)) {
        /* A swapchain image has been acquired, so this buffer must be submitted. */
        SDL_SubmitGPUCommandBuffer(commands);
        return false;
    }
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    start = saturn_perf_now();
    blit_image(commands, gpu->resolved ? gpu->resolved : gpu->image, swapchain,
               width, height, screen_width, screen_height, native_width, margin);
    const bool ok = SDL_SubmitGPUCommandBuffer(commands);
    if (ok)
        saturn_gpu_vdp2_submitted(gpu->vdp2, video);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PRESENT, saturn_perf_now() - start);
    return ok;
}

bool saturn_gpu_video_present_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine, float phase, bool hidden)
{
    SDL_GPUCommandBuffer *commands = hidden ? begin_offscreen(gpu) : SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!commands)
        return false;
    SDL_GPUTexture *swapchain = NULL;
    unsigned screen_width, screen_height;
    if (!hidden && !SDL_AcquireGPUSwapchainTexture(commands, gpu->window, &swapchain, &screen_width, &screen_height)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!hidden && !swapchain)
        return SDL_CancelGPUCommandBuffer(commands);

    SDL_GPUTexture *source = gpu->history[gpu->history_index];
    const bool generated = gpu->valid_motion && phase > 0.001f && phase < 0.999f;
    const unsigned width = gpu->history_width, height = gpu->history_height;
    if (generated) {
        SDL_GPUTexture *inputs[] = {gpu->history[gpu->history_index ^ 1], source, gpu->vectors};
        const struct { uint32_t width, height, block; float phase; } params = {
            width, height, MOTION_BLOCK * (gpu->scale / gpu->grid), phase
        };
        if (!post_pass(commands, gpu->post[INTERPOLATE], inputs, 3, gpu->interpolated, &params, width, height)) {
            if (swapchain)
                SDL_SubmitGPUCommandBuffer(commands);
            else
                SDL_CancelGPUCommandBuffer(commands);
            return false;
        }
        source = gpu->interpolated;
    } else if (gpu->valid_motion && phase <= 0.001f) {
        source = gpu->history[gpu->history_index ^ 1];
    }
    if (swapchain) {
        unsigned native_width;
        const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
        blit_image(commands, source, swapchain, width, height, screen_width, screen_height, native_width, margin);
    }
    const bool ok = hidden ? submit_offscreen(gpu, commands) : SDL_SubmitGPUCommandBuffer(commands);
    if (ok) {
        ++gpu->presents;
        gpu->interpolated_presents += generated;
    }
    return ok;
}

void saturn_gpu_video_motion_counts(const SaturnGpuVideo *gpu, uint64_t *output, uint64_t *interpolated)
{
    *output = gpu->presents;
    *interpolated = gpu->interpolated_presents;
}
