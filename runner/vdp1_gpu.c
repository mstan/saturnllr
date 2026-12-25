#include "vdp1_gpu.h"

#include <SDL3/SDL_error.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum { TILE = 16, THREADS = 8, VRAM_PAGE = 4096, VRAM_PAGES = SATURN_VDP1_VRAM_SIZE / VRAM_PAGE };

typedef struct { unsigned first, count; } TileSpan;
typedef struct { unsigned x0, y0, x1, y1; bool visible; } TileBounds;

struct SaturnGpuVdp1 {
    SDL_GPUDevice *device;
    SDL_GPUComputePipeline *pipeline;
    SDL_GPUBuffer *vram, *commands, *tiles;
    SDL_GPUTransferBuffer *upload;
    TileSpan *spans;
    unsigned commands_bytes, tiles_bytes, upload_bytes, span_count;
    bool memory_uploaded;
};

static SDL_GPUBuffer *storage_buffer(SDL_GPUDevice *device, unsigned size)
{
    const SDL_GPUBufferCreateInfo info = {.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, .size = size};
    return SDL_CreateGPUBuffer(device, &info);
}

SaturnGpuVdp1 *saturn_gpu_vdp1_create(SDL_GPUDevice *device, SDL_GPUShaderFormat format,
                                      const uint8_t *shader, size_t bytes, const char *entry)
{
    SaturnGpuVdp1 *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) {
        SDL_OutOfMemory();
        return NULL;
    }
    gpu->device = device;
    const SDL_GPUComputePipelineCreateInfo pipeline = {
        .code_size = bytes, .code = shader, .entrypoint = entry, .format = format,
        .num_readonly_storage_buffers = 3, .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
        .threadcount_x = THREADS, .threadcount_y = THREADS, .threadcount_z = 1
    };
    gpu->pipeline = SDL_CreateGPUComputePipeline(device, &pipeline);
    if (gpu->pipeline)
        gpu->vram = storage_buffer(device, SATURN_VDP1_VRAM_SIZE);
    if (gpu->vram)
        return gpu;
    saturn_gpu_vdp1_destroy(gpu);
    return NULL;
}

void saturn_gpu_vdp1_destroy(SaturnGpuVdp1 *gpu)
{
    if (!gpu)
        return;
    if (gpu->upload)
        SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->upload);
    if (gpu->tiles)
        SDL_ReleaseGPUBuffer(gpu->device, gpu->tiles);
    if (gpu->commands)
        SDL_ReleaseGPUBuffer(gpu->device, gpu->commands);
    if (gpu->vram)
        SDL_ReleaseGPUBuffer(gpu->device, gpu->vram);
    if (gpu->pipeline)
        SDL_ReleaseGPUComputePipeline(gpu->device, gpu->pipeline);
    free(gpu->spans);
    free(gpu);
}

static unsigned buffer_size(unsigned required)
{
    unsigned size = 4096;
    while (size < required && size <= UINT_MAX / 2)
        size *= 2;
    return size >= required ? size : required;
}

static bool reserve_buffer(SaturnGpuVdp1 *gpu, SDL_GPUBuffer **buffer, unsigned *size, unsigned required)
{
    if (*buffer && required <= *size)
        return true;
    const unsigned capacity = buffer_size(required);
    SDL_GPUBuffer *replacement = storage_buffer(gpu->device, capacity);
    if (!replacement)
        return false;
    if (*buffer)
        SDL_ReleaseGPUBuffer(gpu->device, *buffer);
    *buffer = replacement;
    *size = capacity;
    return true;
}

static bool reserve_upload(SaturnGpuVdp1 *gpu, unsigned required)
{
    if (required <= gpu->upload_bytes)
        return true;
    const SDL_GPUTransferBufferCreateInfo info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = buffer_size(required)
    };
    SDL_GPUTransferBuffer *replacement = SDL_CreateGPUTransferBuffer(gpu->device, &info);
    if (!replacement)
        return false;
    if (gpu->upload)
        SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->upload);
    gpu->upload = replacement;
    gpu->upload_bytes = info.size;
    return true;
}

static TileBounds command_bounds(const SaturnGpuVdp1Surface *surface, const SaturnVdp1GpuCommand *command)
{
    int left = command->x[0], right = left, top = command->y[0], bottom = top;
    const unsigned points = command->type == 6 ? 2 : 4;
    for (unsigned i = 1; i < points; ++i) {
        left = SDL_min(left, command->x[i]);
        right = SDL_max(right, command->x[i]);
        top = SDL_min(top, command->y[i]);
        bottom = SDL_max(bottom, command->y[i]);
    }
    const int origin = (int)surface->origin, scale = (int)surface->scale;
    int x0 = (left + origin - 1) * scale, x1 = (right + origin + 2) * scale - 1;
    int y0 = (top - 1) * scale, y1 = (SDL_min(bottom, command->system_bottom) + 2) * scale - 1;
    if (surface->widescreen) {
        if (command->flags & SATURN_VDP1_GPU_EDGE_LEFT)
            x0 = 0;
        if (command->flags & SATURN_VDP1_GPU_EDGE_RIGHT)
            x1 = (int)surface->width - 1;
    } else {
        x0 = SDL_max(x0, origin * scale);
        x1 = SDL_min(x1, (command->system_right + origin + 1) * scale - 1);
    }
    x0 = SDL_max(x0, 0);
    x1 = SDL_min(x1, (int)surface->width - 1);
    y0 = SDL_max(y0, 0);
    y1 = SDL_min(y1, (int)surface->height - 1);
    if (x0 > x1 || y0 > y1)
        return (TileBounds){0};
    return (TileBounds){(unsigned)x0 / TILE, (unsigned)y0 / TILE,
                       (unsigned)x1 / TILE, (unsigned)y1 / TILE, true};
}

static void bin_commands(TileSpan *tiles, unsigned across, const SaturnGpuVdp1Surface *surface,
                         const SaturnVdp1GpuCommand *commands, unsigned count, uint32_t *references)
{
    for (unsigned i = 0; i < count; ++i) {
        const TileBounds bounds = command_bounds(surface, &commands[i]);
        if (!bounds.visible)
            continue;
        for (unsigned y = bounds.y0; y <= bounds.y1; ++y) {
            TileSpan *row = tiles + y * across;
            for (unsigned x = bounds.x0; x <= bounds.x1; ++x) {
                TileSpan *tile = &row[x];
                if (references)
                    references[tile->first + tile->count] = i;
                ++tile->count;
            }
        }
    }
}

static bool vram_page_changed(const SaturnGpuVdp1 *gpu, const uint64_t *dirty_pages, unsigned page)
{
    return !gpu->memory_uploaded || !dirty_pages || (dirty_pages[page / 64] & (UINT64_C(1) << (page % 64)));
}

static void copy_buffer(SaturnGpuVdp1 *gpu, SDL_GPUCopyPass *pass, SDL_GPUBuffer *buffer,
                        unsigned source_offset, unsigned dest_offset, unsigned bytes, bool cycle)
{
    const SDL_GPUTransferBufferLocation from = {gpu->upload, source_offset};
    const SDL_GPUBufferRegion to = {buffer, dest_offset, bytes};
    SDL_UploadToGPUBuffer(pass, &from, &to, cycle);
}

bool saturn_gpu_vdp1_encode(SaturnGpuVdp1 *gpu, SDL_GPUCommandBuffer *command_buffer,
                            SDL_GPUTexture *output, const SaturnGpuVdp1Surface *surface,
                            const uint8_t *vram, const uint64_t *dirty_pages,
                            const SaturnVdp1GpuCommand *commands, unsigned count)
{
    if (!surface->scale || surface->scale > 64 || surface->origin > SATURN_WIDE_MAX_MARGIN ||
        !surface->width || surface->width > (512 + 2 * SATURN_WIDE_MAX_MARGIN) * surface->scale ||
        !surface->height || surface->height > 256 * surface->scale || count > SATURN_VDP1_VRAM_SIZE / 32 + SATURN_ADDED_POLYGONS)
        return SDL_SetError("Invalid VDP1 surface or draw list");
    const unsigned across = (surface->width + TILE - 1) / TILE;
    const unsigned tile_count = across * ((surface->height + TILE - 1) / TILE);
    if (tile_count > gpu->span_count) {
        TileSpan *spans = realloc(gpu->spans, tile_count * sizeof(*spans));
        if (!spans)
            return SDL_OutOfMemory();
        gpu->spans = spans;
        gpu->span_count = tile_count;
    }
    memset(gpu->spans, 0, tile_count * sizeof(*gpu->spans));
    bin_commands(gpu->spans, across, surface, commands, count, NULL);

    uint64_t references = 0;
    for (unsigned i = 0; i < tile_count; ++i) {
        if (references > UINT_MAX)
            return SDL_SetError("VDP1 tile list exceeds the GPU buffer range");
        TileSpan *tile = &gpu->spans[i];
        tile->first = (unsigned)references;
        references += tile->count;
        tile->count = 0;
    }
    const unsigned command_bytes = count * (unsigned)sizeof(*commands);
    const unsigned references_offset = tile_count * (unsigned)sizeof(*gpu->spans);
    const uint64_t tile_bytes = references_offset + references * sizeof(uint32_t);
    if (SATURN_VDP1_VRAM_SIZE + command_bytes + tile_bytes > UINT_MAX)
        return SDL_SetError("VDP1 draw exceeds the GPU transfer buffer range");
    const unsigned tile_offset = SATURN_VDP1_VRAM_SIZE + command_bytes;
    if (!reserve_buffer(gpu, &gpu->commands, &gpu->commands_bytes, command_bytes) ||
        !reserve_buffer(gpu, &gpu->tiles, &gpu->tiles_bytes, (unsigned)tile_bytes) ||
        !reserve_upload(gpu, (unsigned)(tile_offset + tile_bytes)))
        return false;

    uint8_t *upload = SDL_MapGPUTransferBuffer(gpu->device, gpu->upload, true);
    if (!upload)
        return false;
    if (count) {
        if (!gpu->memory_uploaded || !dirty_pages) {
            memcpy(upload, vram, SATURN_VDP1_VRAM_SIZE);
        } else {
            for (unsigned page = 0; page < VRAM_PAGES; ++page) {
                const unsigned offset = page * VRAM_PAGE;
                if (vram_page_changed(gpu, dirty_pages, page))
                    memcpy(upload + offset, vram + offset, VRAM_PAGE);
            }
        }
        memcpy(upload + SATURN_VDP1_VRAM_SIZE, commands, command_bytes);
    }
    bin_commands(gpu->spans, across, surface, commands, count,
                 (uint32_t *)(upload + tile_offset + references_offset));
    memcpy(upload + tile_offset, gpu->spans, references_offset);
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->upload);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(command_buffer);
    if (count) {
        unsigned page = 0;
        while (page < VRAM_PAGES) {
            if (!vram_page_changed(gpu, dirty_pages, page)) {
                ++page;
                continue;
            }
            const unsigned first = page++;
            while (page < VRAM_PAGES && vram_page_changed(gpu, dirty_pages, page))
                ++page;
            copy_buffer(gpu, copy, gpu->vram, first * VRAM_PAGE, first * VRAM_PAGE, (page - first) * VRAM_PAGE, false);
        }
        copy_buffer(gpu, copy, gpu->commands, SATURN_VDP1_VRAM_SIZE, 0, command_bytes, true);
    }
    copy_buffer(gpu, copy, gpu->tiles, tile_offset, 0, (unsigned)tile_bytes, true);
    SDL_EndGPUCopyPass(copy);

    const uint32_t uniforms[] = {
        surface->width, surface->height, surface->scale, surface->origin,
        across, references_offset, surface->clear, surface->erase,
        (uint32_t)surface->erase_left, (uint32_t)surface->erase_top,
        (uint32_t)surface->erase_right, (uint32_t)surface->erase_bottom,
        surface->erase_color, surface->widescreen, surface->active_width, 0
    };
    SDL_PushGPUComputeUniformData(command_buffer, 0, uniforms, sizeof(uniforms));
    const SDL_GPUStorageTextureReadWriteBinding target = {.texture = output};
    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(command_buffer, &target, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, gpu->pipeline);
    SDL_GPUBuffer *buffers[] = {gpu->vram, gpu->commands, gpu->tiles};
    SDL_BindGPUComputeStorageBuffers(pass, 0, buffers, SDL_arraysize(buffers));
    SDL_DispatchGPUCompute(pass, (surface->width + THREADS - 1) / THREADS, (surface->height + THREADS - 1) / THREADS, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

void saturn_gpu_vdp1_submitted(SaturnGpuVdp1 *gpu)
{
    gpu->memory_uploaded = true;
}
