#include "vdp2_gpu.h"
#include "../engine/vdp2_gpu_frame.h"

#include <SDL3/SDL_error.h>

#include <stdlib.h>
#include <string.h>

enum {
    VIDEO_MEMORY_BYTES = SATURN_VDP2_VRAM_BYTES + SATURN_VDP2_CRAM_BYTES,
    THREADS_X = 8, THREADS_Y = 8
};

struct SaturnGpuVdp2 {
    SDL_GPUDevice *device;
    SDL_GPUComputePipeline *pipeline;
    SDL_GPUBuffer *memory, *parameters;
    SDL_GPUTransferBuffer *upload;
    SaturnVdp2GpuFrame frame;
    bool memory_uploaded;
};

SaturnGpuVdp2 *saturn_gpu_vdp2_create(SDL_GPUDevice *device, SDL_GPUShaderFormat format,
                                      const uint8_t *shader, size_t bytes, const char *entry)
{
    SaturnGpuVdp2 *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) {
        SDL_OutOfMemory();
        return NULL;
    }
    gpu->device = device;
    const SDL_GPUComputePipelineCreateInfo pipeline = {
        .code_size = bytes, .code = shader, .entrypoint = entry, .format = format,
        .num_readonly_storage_textures = 1, .num_readonly_storage_buffers = 2,
        .num_readwrite_storage_textures = 1, .num_uniform_buffers = 1,
        .threadcount_x = THREADS_X, .threadcount_y = THREADS_Y, .threadcount_z = 1
    };
    gpu->pipeline = SDL_CreateGPUComputePipeline(device, &pipeline);
    if (!gpu->pipeline)
        goto fail;
    const SDL_GPUBufferCreateInfo memory = {
        .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, .size = VIDEO_MEMORY_BYTES
    };
    const SDL_GPUBufferCreateInfo params = {
        .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, .size = sizeof(gpu->frame)
    };
    const SDL_GPUTransferBufferCreateInfo upload = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = VIDEO_MEMORY_BYTES + sizeof(gpu->frame)
    };
    gpu->memory = SDL_CreateGPUBuffer(device, &memory);
    gpu->parameters = SDL_CreateGPUBuffer(device, &params);
    gpu->upload = SDL_CreateGPUTransferBuffer(device, &upload);
    if (gpu->memory && gpu->parameters && gpu->upload)
        return gpu;
fail:
    saturn_gpu_vdp2_destroy(gpu);
    return NULL;
}

void saturn_gpu_vdp2_destroy(SaturnGpuVdp2 *gpu)
{
    if (!gpu)
        return;
    if (gpu->upload)
        SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->upload);
    if (gpu->parameters)
        SDL_ReleaseGPUBuffer(gpu->device, gpu->parameters);
    if (gpu->memory)
        SDL_ReleaseGPUBuffer(gpu->device, gpu->memory);
    if (gpu->pipeline)
        SDL_ReleaseGPUComputePipeline(gpu->device, gpu->pipeline);
    free(gpu);
}

typedef struct { unsigned offset, size; } Vdp2Upload;

static unsigned stage_memory(const SaturnGpuVdp2 *gpu, const SaturnVdp2 *video, uint8_t *upload,
                             Vdp2Upload ranges[SATURN_VDP2_UPLOAD_PAGES + 1])
{
    unsigned count = 0;
    for (unsigned i = 0; i < SATURN_VDP2_UPLOAD_PAGES; ++i) {
        if (gpu->memory_uploaded && !(video->vram_upload_pages[i / 64] & (UINT64_C(1) << (i % 64))))
            continue;
        const unsigned offset = i * SATURN_VDP2_UPLOAD_PAGE;
        if (count && ranges[count - 1].offset + ranges[count - 1].size == offset)
            ranges[count - 1].size += SATURN_VDP2_UPLOAD_PAGE;
        else
            ranges[count++] = (Vdp2Upload){offset, SATURN_VDP2_UPLOAD_PAGE};
    }
    for (unsigned i = 0; i < count; ++i)
        memcpy(upload + ranges[i].offset, video->vram + ranges[i].offset, ranges[i].size);
    if (!gpu->memory_uploaded || video->cram_upload_needed) {
        memcpy(upload + SATURN_VDP2_VRAM_BYTES, video->cram, SATURN_VDP2_CRAM_BYTES);
        ranges[count++] = (Vdp2Upload){SATURN_VDP2_VRAM_BYTES, SATURN_VDP2_CRAM_BYTES};
    }
    return count;
}

uint64_t saturn_gpu_vdp2_scene(SaturnGpuVdp2 *gpu, const SaturnVdp2 *video, unsigned margin, unsigned side_layers, bool *touched)
{
    *touched = video->cram_upload_needed;
    for (unsigned i = 0; i < SATURN_VDP2_UPLOAD_PAGES / 64; ++i)
        *touched = *touched || video->vram_upload_pages[i];
    uint64_t hash = 0;
    if (!saturn_vdp2_gpu_prepare(video, margin, side_layers, &gpu->frame))
        return hash;
    const uint8_t *bytes = (const uint8_t *)&gpu->frame;
    for (size_t i = 0; i + sizeof(uint64_t) <= sizeof(gpu->frame); i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, bytes + i, sizeof(word));
        hash = (hash ^ word) * UINT64_C(0x9e3779b97f4a7c15);
        hash ^= hash >> 32;
    }
    return hash;
}

bool saturn_gpu_vdp2_encode(SaturnGpuVdp2 *gpu, const SaturnVdp2 *video, SDL_GPUCommandBuffer *commands,
                            SDL_GPUTexture *sprites, unsigned sprite_scale, unsigned sprite_offset,
                            SDL_GPUTexture *output,
                            unsigned width, unsigned height, unsigned margin, unsigned side_layers, bool fine_lines)
{
    if (!saturn_vdp2_gpu_prepare(video, margin, side_layers, &gpu->frame))
        return SDL_SetError("Unsupported VDP2 scene (TVMD=%04x, BGON=%04x, CCCTL=%04x)",
                            video->tvmd, video->registers[0x020 / 2], video->registers[0x0ec / 2]);

    uint8_t *upload = SDL_MapGPUTransferBuffer(gpu->device, gpu->upload, true);
    if (!upload)
        return false;
    Vdp2Upload ranges[SATURN_VDP2_UPLOAD_PAGES + 1];
    const unsigned count = stage_memory(gpu, video, upload, ranges);
    memcpy(upload + VIDEO_MEMORY_BYTES, &gpu->frame, sizeof(gpu->frame));
    SDL_UnmapGPUTransferBuffer(gpu->device, gpu->upload);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    for (unsigned i = 0; i < count; ++i) {
        const SDL_GPUTransferBufferLocation source = {gpu->upload, ranges[i].offset};
        const SDL_GPUBufferRegion region = {gpu->memory, ranges[i].offset, ranges[i].size};
        SDL_UploadToGPUBuffer(copy, &source, &region, false);
    }
    const SDL_GPUTransferBufferLocation source = {gpu->upload, VIDEO_MEMORY_BYTES};
    const SDL_GPUBufferRegion region = {gpu->parameters, 0, sizeof(gpu->frame)};
    SDL_UploadToGPUBuffer(copy, &source, &region, true);
    SDL_EndGPUCopyPass(copy);

    const uint32_t uniforms[8] = {width, height, sprite_scale, sprite_offset, fine_lines};
    SDL_PushGPUComputeUniformData(commands, 0, uniforms, sizeof(uniforms));
    const SDL_GPUStorageTextureReadWriteBinding target = {.texture = output, .cycle = true};
    SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(commands, &target, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, gpu->pipeline);
    SDL_BindGPUComputeStorageTextures(pass, 0, &sprites, 1);
    SDL_GPUBuffer *buffers[] = {gpu->memory, gpu->parameters};
    SDL_BindGPUComputeStorageBuffers(pass, 0, buffers, SDL_arraysize(buffers));
    SDL_DispatchGPUCompute(pass, (width + THREADS_X - 1) / THREADS_X, (height + THREADS_Y - 1) / THREADS_Y, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

void saturn_gpu_vdp2_submitted(SaturnGpuVdp2 *gpu, SaturnVdp2 *video)
{
    gpu->memory_uploaded = true;
    memset(video->vram_upload_pages, 0, sizeof(video->vram_upload_pages));
    video->cram_upload_needed = false;
}
