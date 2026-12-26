#include "gpu_video.h"

#include "motion_pace.h"
#include "present_layout.h"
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

enum { FRAME_WIDTH = 512, FRAME_HEIGHT = 256, DRAW_CAPACITY = SATURN_VDP1_VRAM_SIZE / 32 + SATURN_ADDED_POLYGONS, DRAW_QUEUE = 6,
       MOTION_BLOCK = 8 };
enum { PRESENT, RESOLVE, REDUCE, MOTION, CUT, INTERPOLATE, POST_PASSES };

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
    SDL_GPUTexture *resolved, *presented;
    /* Frame interpolation: the last pictures and their small copies, and what the pair on show has in common. */
    SDL_GPUTexture *history[SATURN_MOTION_PICTURES], *reduced[SATURN_MOTION_PICTURES], *vectors, *cut, *interpolated;
    SaturnMotionPace pace;
    SaturnMotionSpan span;
    uint64_t estimated_pair, drawn[2], shown_key; /* drawn: what is in each VDP1 buffer. */
    TextureTransfer download, upload;
    SaturnVdp1GpuCommand *draws;
    uint8_t *guest_frames;
    SDL_GPUFence *draw_queue[DRAW_QUEUE];
    uint64_t presents, interpolated_presents, pictures;
    unsigned scale, grid, samples, queue_head, history_width, history_height, history_scale;
    unsigned presented_width, presented_height;
    bool ready[2], readable[2], interpolation, fine_lines, hard_scaling;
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
    ++gpu->drawn[0];
    ++gpu->drawn[1];
    gpu->history_width = 0;
}

unsigned saturn_gpu_video_display_height(void)
{
    SDL_SetMainReady();
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
        return 0;
    const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    const unsigned height = mode ? (unsigned)((float)mode->h * mode->pixel_density + 0.5f) : 0;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return height;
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

static uint64_t mix(uint64_t hash, const void *data, size_t size)
{
    const uint8_t *bytes = data;
    for (; size >= sizeof(uint64_t); size -= sizeof(uint64_t), bytes += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, bytes, sizeof(word));
        hash = (hash ^ word) * UINT64_C(0x9e3779b97f4a7c15);
        hash ^= hash >> 32;
    }
    while (size--)
        hash = (hash ^ *bytes++) * UINT64_C(1099511628211);
    return hash;
}

/* A game may draw the same picture again into its other buffer. Tell pictures apart by what went into them. */
static void note_drawing(SaturnGpuVideo *gpu, const SaturnVdp1 *video, unsigned buffer, unsigned count, const SaturnVdp1Erase *erase)
{
    uint64_t *drawn = &gpu->drawn[buffer];
    if (!gpu->interpolation)
        return;
    if (erase) {
        if (erase->left == 0 && erase->top == 0 && erase->right >= 319 && erase->bottom >= 223)
            *drawn = 0; /* Nothing of the last picture is left. */
        const uint32_t area[] = {(uint32_t)erase->left, (uint32_t)erase->top, (uint32_t)erase->right, (uint32_t)erase->bottom, erase->color};
        *drawn = mix(*drawn, area, sizeof(area));
    }
    if (!count)
        return;
    static const uint64_t none[sizeof(video->vram_upload_pages) / sizeof(uint64_t)];
    if (memcmp(video->vram_upload_pages, none, sizeof(none))) /* New textures. */
        *drawn = mix(*drawn, &gpu->pace.field, sizeof(gpu->pace.field));
    *drawn = mix(*drawn, gpu->draws, count * sizeof(*gpu->draws));
}

static bool draw(SaturnGpuVideo *gpu, const SaturnVdp1 *video, unsigned buffer,
                 unsigned count, const SaturnVdp1Erase *erase)
{
    if (!count && !erase && gpu->ready[buffer])
        return true;
    note_drawing(gpu, video, buffer, count, erase);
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
    const uint32_t written[] = {offset, size, value};
    gpu->drawn[buffer] = mix(gpu->drawn[buffer], written, sizeof(written));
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

/* Image samples per sprite sample. One pixel cannot hold the two high-resolution dots of a VDP1 dot,
 * so an unscaled picture is composed at twice the size and keeps its shape. */
static unsigned compose_factor(const SaturnGpuVideo *gpu, const SaturnVdp2 *video)
{
    const unsigned scale = gpu->scale / gpu->grid;
    return saturn_vdp2_high_resolution(video) ? saturn_runner_high_scale(scale) / scale : 1;
}

static bool compose(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, const SaturnVdp2 *video,
                    unsigned buffer, unsigned margin, unsigned side_layers, SDL_GPUTexture *resolve,
                    unsigned *width, unsigned *height)
{
    const unsigned native_width = video->tvmd & 1 ? 352 : 320;
    const unsigned native_height = video->tvmd & 0x10 ? 240 : 224;
    const unsigned factor = compose_factor(gpu, video), scale = gpu->scale * factor;
    *width = (native_width + 2 * margin) * scale;
    *height = native_height * scale;
    const unsigned offset = (SATURN_WIDE_MAX_MARGIN - margin) * scale;
    if (!saturn_gpu_vdp2_encode(gpu->vdp2, video, commands, gpu->sprite[buffer], factor, offset,
                                gpu->image, *width, *height, margin, side_layers, gpu->fine_lines))
        return false;
    if (!resolve)
        return true;
    *width /= gpu->grid;
    *height /= gpu->grid;
    const uint32_t params[] = {*width, *height, gpu->grid, gpu->samples};
    return post_pass(commands, gpu->post[RESOLVE], &gpu->image, 1, resolve, params, *width, *height);
}

/* resolve: where the picture goes, or NULL for gpu->resolved or gpu->image. */
static bool render_offscreen(SaturnGpuVideo *gpu, SaturnVdp2 *video, unsigned buffer,
                             unsigned margin, unsigned side_layers, unsigned *width, unsigned *height,
                             SDL_GPUTexture *resolve)
{
    if (!draw(gpu, NULL, buffer, 0, NULL))
        return false;
    SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
    if (!commands)
        return false;
    if (!compose(gpu, commands, video, buffer, margin, side_layers, resolve ? resolve : gpu->resolved, width, height)) {
        SDL_CancelGPUCommandBuffer(commands);
        fprintf(stderr, "Saturn GPU composition failed: %s\n", SDL_GetError());
        return false;
    }
    if (!submit_offscreen(gpu, commands))
        return false;
    saturn_gpu_vdp2_submitted(gpu->vdp2, video);
    return true;
}

static bool render_field(SaturnGpuVideo *gpu, const SaturnMachine *machine, SDL_GPUTexture *resolve, unsigned *width, unsigned *height)
{
    unsigned buffer, native_width;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    const uint64_t start = saturn_perf_now();
    const bool ok = render_offscreen(gpu, video, buffer, margin,
                                     saturn_machine_wide_side_layers(machine, SATURNLLR_WIDE_SIDE_LAYERS), width, height, resolve);
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    return ok;
}

bool saturn_gpu_video_render(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    unsigned width, height;
    return render_field(gpu, machine, NULL, &width, &height);
}

/* Compare the two pictures of a pair, once. */
static bool estimate_motion(SaturnGpuVideo *gpu)
{
    const SaturnMotionSpan *span = &gpu->span;
    if (span->from == span->to || span->pair == gpu->estimated_pair)
        return true;
    SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
    if (!commands)
        return false;
    const unsigned width = gpu->history_width, height = gpu->history_height, scale = gpu->history_scale, block = MOTION_BLOCK * scale;
    const uint32_t params[] = {width, height, scale, block};
    SDL_GPUTexture *pictures[] = {gpu->history[span->from], gpu->history[span->to], gpu->reduced[span->from], gpu->reduced[span->to]};
    SDL_GPUTexture *compared[] = {gpu->reduced[span->from], gpu->reduced[span->to], gpu->vectors};
    if (!post_pass(commands, gpu->post[MOTION], pictures, 4, gpu->vectors, params, (width + block - 1) / block, (height + block - 1) / block) ||
        !post_pass(commands, gpu->post[CUT], compared, 3, gpu->cut, params, 1, 1)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    gpu->estimated_pair = span->pair;
    return submit_offscreen(gpu, commands);
}

bool saturn_gpu_video_prepare_motion(SaturnGpuVideo *gpu, const SaturnMachine *machine)
{
    unsigned buffer, native_width;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    const unsigned scale = gpu->scale / gpu->grid * compose_factor(gpu, video);
    const unsigned width = ((video->tvmd & 1 ? 352 : 320) + 2 * margin) * scale, height = (video->tvmd & 0x10 ? 240 : 224) * scale;
    if (width != gpu->history_width || height != gpu->history_height || scale != gpu->history_scale) {
        saturn_motion_reset(&gpu->pace);
        gpu->estimated_pair = UINT64_MAX;
    }
    bool touched;
    const uint64_t scene = saturn_gpu_vdp2_scene(gpu->vdp2, video, margin,
                                                 saturn_machine_wide_side_layers(machine, SATURNLLR_WIDE_SIDE_LAYERS), &touched);
    const uint64_t key = mix(scene, &gpu->drawn[buffer], sizeof(gpu->drawn[buffer]));
    const int place = saturn_motion_next(&gpu->pace, key != gpu->shown_key, touched);
    if (place >= 0) {
        gpu->shown_key = key;
        ++gpu->pictures;
        if (!render_field(gpu, machine, gpu->history[place], &gpu->history_width, &gpu->history_height))
            return false;
        gpu->history_scale = scale;
        SDL_GPUCommandBuffer *commands = begin_offscreen(gpu);
        const uint32_t params[] = {width, height, scale, 0};
        if (!commands)
            return false;
        if (!post_pass(commands, gpu->post[REDUCE], &gpu->history[place], 1, gpu->reduced[place], params,
                       width / (4 * scale), height / (4 * scale))) {
            SDL_CancelGPUCommandBuffer(commands);
            return false;
        }
        if (!submit_offscreen(gpu, commands))
            return false;
    }
    gpu->span = saturn_motion_span(&gpu->pace);
    return estimate_motion(gpu);
}

static bool copy_pixels(SaturnGpuVideo *gpu, const SDL_GPUTextureRegion *region, uint8_t *rgb)
{
    const unsigned pitch = transfer_pitch(region->w);
    const uint8_t *pixels = download_texture(gpu, region, pitch);
    if (!pixels)
        return false;
    for (unsigned y = 0; y < region->h; ++y) {
        const uint8_t *source = pixels + (size_t)y * pitch * 4;
        for (unsigned x = 0; x < region->w; ++x, rgb += 3, source += 4)
            memcpy(rgb, source, 3);
    }
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->download.buffer);
    return true;
}

static bool capture(void *user, SaturnVdp2 *video, unsigned buffer, unsigned margin, unsigned side_layers,
                    uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height)
{
    SaturnGpuVideo *gpu = user;
    if (!render_offscreen(gpu, video, buffer, margin, side_layers, width, height, NULL) ||
        (size_t)*width * *height * 3 > capacity)
        return false;
    const SDL_GPUTextureRegion region = {
        .texture = gpu->resolved ? gpu->resolved : gpu->image, .w = *width, .h = *height, .d = 1
    };
    return copy_pixels(gpu, &region, rgb);
}

static const SaturnGpuVideoOps video_ops = {reset, plot, erase, read_guest, write_guest, framebuffers, capture};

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
    {present_##format, resolve_##format, reduce_##format, motion_##format, cut_##format, interpolate_##format}, \
    {sizeof(present_##format), sizeof(resolve_##format), sizeof(reduce_##format), sizeof(motion_##format), sizeof(cut_##format), \
     sizeof(interpolate_##format)}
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
    static const unsigned sources[POST_PASSES] = {[PRESENT] = 1, [RESOLVE] = 1, [REDUCE] = 1, [MOTION] = 4, [CUT] = 3, [INTERPOLATE] = 4};
    for (unsigned pass = 0; pass < POST_PASSES; ++pass) {
        if (pass == PRESENT ? gpu->hard_scaling : pass == RESOLVE ? gpu->samples == 1 && !motion : !motion)
            continue;
        const SDL_GPUComputePipelineCreateInfo info = {
            .code = code->post[pass], .code_size = code->post_bytes[pass],
            .entrypoint = code->entry, .format = code->format, .num_readonly_storage_textures = sources[pass],
            .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
            .threadcount_x = 8, .threadcount_y = 8, .threadcount_z = 1
        };
        gpu->post[pass] = SDL_CreateGPUComputePipeline(gpu->device, &info);
        if (!gpu->post[pass])
            return false;
    }
    const SDL_GPUTextureUsageFlags usage = SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ |
        SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    const unsigned blocks_wide = (SATURN_RUNNER_MAX_WIDTH + MOTION_BLOCK - 1) / MOTION_BLOCK;
    const unsigned blocks_high = (SATURN_RUNNER_MAX_HEIGHT + MOTION_BLOCK - 1) / MOTION_BLOCK;
    const unsigned width = SATURN_RUNNER_MAX_WIDTH * saturn_runner_high_scale(scale);
    const unsigned height = SATURN_RUNNER_MAX_HEIGHT * saturn_runner_high_scale(scale);
    if (gpu->samples > 1) {
        gpu->resolved = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, width, height);
        if (!gpu->resolved)
            return false;
    }
    if (!motion)
        return true;
    bool pictures = true;
    for (unsigned i = 0; i < SATURN_MOTION_PICTURES; ++i) {
        gpu->history[i] = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, width, height);
        gpu->reduced[i] = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage,
                                         SATURN_RUNNER_MAX_WIDTH / 4, SATURN_RUNNER_MAX_HEIGHT / 4);
        pictures = pictures && gpu->history[i] && gpu->reduced[i];
    }
    gpu->interpolated = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, usage, width, height);
    gpu->vectors = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, usage, blocks_wide, blocks_high);
    gpu->cut = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage, 1, 1);
    return pictures && gpu->interpolated && gpu->vectors && gpu->cut;
}

SaturnGpuVideo *saturn_gpu_video_open(SaturnMachine *machine, const SaturnGpuVideoOptions *options)
{
    const unsigned scale = options->scale, samples = options->samples;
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
    gpu->fine_lines = options->fine_lines;
    gpu->hard_scaling = options->hard_scaling;
    gpu->interpolation = options->interpolation;
    SDL_GPUShaderFormat formats = 0;
    for (unsigned i = 0; i < SDL_arraysize(shaders); ++i)
        formats |= shaders[i].format;
    gpu->device = SDL_CreateGPUDevice(formats, false, options->driver);
    if (gpu->device) {
        const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(gpu->device);
        for (unsigned i = 0; i < SDL_arraysize(shaders); ++i) {
            const VideoShaders *code = &shaders[i];
            if (!(supported & code->format))
                continue;
            gpu->vdp1 = saturn_gpu_vdp1_create(gpu->device, code->format, code->sprite, code->sprite_bytes, code->entry);
            if (gpu->vdp1)
                gpu->vdp2 = saturn_gpu_vdp2_create(gpu->device, code->format, code->background, code->background_bytes, code->entry);
            if (gpu->vdp2 && !create_post(gpu, code, scale, options->interpolation))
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
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ,
            SATURN_RUNNER_MAX_WIDTH * saturn_runner_high_scale(scale) * gpu->grid,
            SATURN_RUNNER_MAX_HEIGHT * saturn_runner_high_scale(scale) * gpu->grid);
        gpu->draws = malloc(DRAW_CAPACITY * sizeof(*gpu->draws));
        if (!gpu->draws)
            SDL_OutOfMemory();
    }
    if (gpu->draws && gpu->image && gpu->sprite[0] && gpu->sprite[1]) {
        saturn_machine_set_gpu_video(machine, &video_ops, gpu);
        printf("video=gpu driver=%s scale=%u samples=%u raster=%u lines=%s scaling=%s\n",
               SDL_GetGPUDeviceDriver(gpu->device), scale, samples, gpu->scale,
               gpu->fine_lines ? "fine" : "console", gpu->hard_scaling ? "hard" : "even");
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
        for (unsigned i = 0; i < SATURN_MOTION_PICTURES; ++i) {
            if (gpu->history[i])
                SDL_ReleaseGPUTexture(gpu->device, gpu->history[i]);
            if (gpu->reduced[i])
                SDL_ReleaseGPUTexture(gpu->device, gpu->reduced[i]);
        }
        SDL_GPUTexture *post_images[] = {gpu->presented, gpu->resolved, gpu->vectors, gpu->cut, gpu->interpolated};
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

/* Scale the picture to its place in the window. The result is the texture to copy there, and its size. */
static SDL_GPUTexture *scale_image(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *image,
                                   unsigned *width, unsigned *height, const SaturnPresentRect *layout)
{
    const unsigned w = (unsigned)layout->width, h = (unsigned)layout->height;
    /* Whole multiples are even already. */
    if (gpu->hard_scaling || (w % *width == 0 && h % *height == 0))
        return image;
    if (gpu->presented_width != w || gpu->presented_height != h) {
        if (gpu->presented)
            SDL_ReleaseGPUTexture(gpu->device, gpu->presented);
        gpu->presented = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h);
        gpu->presented_width = gpu->presented ? w : 0;
        gpu->presented_height = gpu->presented ? h : 0;
        if (!gpu->presented)
            return NULL;
    }
    const uint32_t params[] = {*width, *height, w, h};
    if (!post_pass(commands, gpu->post[PRESENT], &image, 1, gpu->presented, params, w, h))
        return NULL;
    *width = w;
    *height = h;
    return gpu->presented;
}

static bool show_image(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *image,
                       SDL_GPUTexture *screen, unsigned width, unsigned height,
                       unsigned screen_width, unsigned screen_height, unsigned native_width, unsigned margin)
{
    const SaturnPresentRect layout = saturn_present_layout((int)screen_width, (int)screen_height,
                                                           native_width + margin * 2, native_width);
    if (layout.width <= 0 || layout.height <= 0)
        return true;
    image = scale_image(gpu, commands, image, &width, &height, &layout);
    if (!image)
        return false;
    const SDL_GPUBlitInfo blit = {
        .source = {.texture = image, .w = width, .h = height},
        .destination = {.texture = screen, .x = (Uint32)layout.x, .y = (Uint32)layout.y,
                        .w = (Uint32)layout.width, .h = (Uint32)layout.height},
        .load_op = SDL_GPU_LOADOP_CLEAR, .clear_color = {.a = 1}, .filter = SDL_GPU_FILTER_NEAREST
    };
    SDL_BlitGPUTexture(commands, &blit);
    return true;
}

/* The picture this far into the field that was prepared last. */
static SDL_GPUTexture *motion_picture(SaturnGpuVideo *gpu, SDL_GPUCommandBuffer *commands, float phase, bool *generated)
{
    const SaturnMotionSpan *span = &gpu->span;
    const float time = (float)(span->begin + span->length * phase);
    SDL_GPUTexture *source = gpu->history[time > 0.001f ? span->to : span->from];
    *generated = span->from != span->to && time > 0.001f && time < 0.999f;
    if (!*generated)
        return source;
    SDL_GPUTexture *inputs[] = {gpu->history[span->from], source, gpu->vectors, gpu->cut};
    const struct { uint32_t width, height, block; float phase; } params = {
        gpu->history_width, gpu->history_height, MOTION_BLOCK * gpu->history_scale, time
    };
    return post_pass(commands, gpu->post[INTERPOLATE], inputs, 4, gpu->interpolated, &params, params.width, params.height) ?
           gpu->interpolated : NULL;
}

bool saturn_gpu_video_capture_window(SaturnGpuVideo *gpu, const SaturnMachine *machine, uint8_t *rgb,
                                     unsigned screen_width, unsigned screen_height)
{
    unsigned buffer, native_width, width, height;
    SaturnVdp2 *video = saturn_machine_gpu_backgrounds(machine, &buffer);
    const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
    const bool motion = gpu->interpolated != NULL;
    if (!motion && !render_offscreen(gpu, video, buffer, margin,
                                     saturn_machine_wide_side_layers(machine, SATURNLLR_WIDE_SIDE_LAYERS), &width, &height, NULL))
        return false;
    SDL_GPUTexture *screen = create_texture(gpu->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, screen_width, screen_height);
    SDL_GPUCommandBuffer *commands = screen ? begin_offscreen(gpu) : NULL;
    bool ok = commands != NULL;
    SDL_GPUTexture *source = gpu->resolved ? gpu->resolved : gpu->image;
    if (ok && motion) {
        bool generated;
        source = motion_picture(gpu, commands, 0.5f, &generated);
        width = gpu->history_width;
        height = gpu->history_height;
    }
    if (ok && (!source || !show_image(gpu, commands, source, screen, width, height, screen_width, screen_height, native_width, margin))) {
        SDL_CancelGPUCommandBuffer(commands);
        ok = false;
    }
    ok = ok && submit_offscreen(gpu, commands);
    if (ok) {
        const SDL_GPUTextureRegion region = {.texture = screen, .w = screen_width, .h = screen_height, .d = 1};
        ok = copy_pixels(gpu, &region, rgb);
    }
    if (screen)
        SDL_ReleaseGPUTexture(gpu->device, screen);
    return ok;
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
    if (!compose(gpu, commands, video, buffer, margin,
                 saturn_machine_wide_side_layers(machine, SATURNLLR_WIDE_SIDE_LAYERS), gpu->resolved, &width, &height)) {
        /* A swapchain image has been acquired, so this buffer must be submitted. */
        SDL_SubmitGPUCommandBuffer(commands);
        return false;
    }
    saturn_machine_perf_frontend(machine, SATURN_PERF_COMPOSE, saturn_perf_now() - start);
    start = saturn_perf_now();
    const bool shown = show_image(gpu, commands, gpu->resolved ? gpu->resolved : gpu->image, swapchain,
                                  width, height, screen_width, screen_height, native_width, margin);
    const bool ok = SDL_SubmitGPUCommandBuffer(commands) && shown;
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

    bool generated;
    const unsigned width = gpu->history_width, height = gpu->history_height;
    SDL_GPUTexture *source = motion_picture(gpu, commands, phase, &generated);
    if (!source) {
        if (swapchain)
            SDL_SubmitGPUCommandBuffer(commands);
        else
            SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    bool shown = true;
    if (swapchain) {
        unsigned native_width;
        const unsigned margin = saturn_machine_wide_margin(machine, &native_width);
        shown = show_image(gpu, commands, source, swapchain, width, height, screen_width, screen_height, native_width, margin);
    }
    const bool ok = (hidden ? submit_offscreen(gpu, commands) : SDL_SubmitGPUCommandBuffer(commands)) && shown;
    if (ok) {
        ++gpu->presents;
        gpu->interpolated_presents += generated;
    }
    return ok;
}

void saturn_gpu_video_motion_counts(const SaturnGpuVideo *gpu, uint64_t *output, uint64_t *interpolated, uint64_t *pictures)
{
    *pictures = gpu->pictures;
    *output = gpu->presents;
    *interpolated = gpu->interpolated_presents;
}
