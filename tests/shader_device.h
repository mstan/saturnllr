/* A Direct3D 12 device for the shader tests. SDL is the only other thing they need. */
#ifndef SATURNLLR_TESTS_SHADER_DEVICE_H
#define SATURNLLR_TESTS_SHADER_DEVICE_H

#include <SDL3/SDL.h>

#include <stdbool.h>
#include <stdio.h>

enum { SKIPPED = 77, REPORTED_SCENES = 8 }; /* CMakeLists.txt tells CTest what 77 means. */

static SDL_GPUDevice *device;

static bool open_device(void)
{
    if (SDL_Init(SDL_INIT_VIDEO))
        device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL, false, "direct3d12");
    if (!device)
        printf("Skipped: no Direct3D 12 device (%s)\n", SDL_GetError());
    return device != NULL;
}

static bool device_failed(const char *what)
{
    fprintf(stderr, "%s: %s\n", what, SDL_GetError());
    return false;
}

/* Submits the commands and returns the whole texture, 4 bytes a dot. Unmap and release it with done_reading. */
static const void *read_texture(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *texture, unsigned width, unsigned height,
                                SDL_GPUTransferBuffer **transfer)
{
    const SDL_GPUTransferBufferCreateInfo info = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = width * height * 4};
    *transfer = SDL_CreateGPUTransferBuffer(device, &info);
    if (!*transfer)
        return NULL;
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    const SDL_GPUTextureRegion from = {.texture = texture, .w = width, .h = height, .d = 1};
    const SDL_GPUTextureTransferInfo to = {.transfer_buffer = *transfer, .pixels_per_row = width, .rows_per_layer = height};
    SDL_DownloadFromGPUTexture(pass, &from, &to);
    SDL_EndGPUCopyPass(pass);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence)
        return NULL;
    const bool finished = SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);
    return finished ? SDL_MapGPUTransferBuffer(device, *transfer, false) : NULL;
}

static void done_reading(SDL_GPUTransferBuffer *transfer)
{
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
}

#endif
