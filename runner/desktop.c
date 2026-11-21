#include "desktop.h"
#include "video.h"

#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <stdio.h>
#include <stdlib.h>

struct SaturnDesktop {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *image;
    SDL_AudioStream *audio;
    SDL_Gamepad *pads[2];
    uint8_t rgb[SATURN_RUNNER_MAX_RGB];
    int16_t samples[1024 * 2];
    unsigned width, height, sample_count;
    uint64_t deadline;
    bool audio_failed, fit;
};

static bool set_fullscreen(SDL_Window *window, unsigned fullscreen, int width, int height)
{
    if (fullscreen == 2) {
        SDL_DisplayMode mode;
        if (!SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(window), width, height, 0, true, &mode) ||
            !SDL_SetWindowFullscreenMode(window, &mode))
            return false;
    }
    return !fullscreen || SDL_SetWindowFullscreen(window, true);
}

SaturnDesktop *saturn_desktop_open(const char *title, bool fit, unsigned scale,
                                  unsigned fullscreen, unsigned volume)
{
    SaturnDesktop *desktop = calloc(1, sizeof(*desktop));
    if (!desktop)
        return NULL;
    desktop->fit = fit;
    SDL_SetMainReady();
    const SDL_AudioSpec spec = {.format = SDL_AUDIO_S16, .channels = 2, .freq = 44100};
    const int height = 240 * (int)scale;
    const int width = height * (fit ? 16 : 12) / 9;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD) &&
        SDL_CreateWindowAndRenderer(title, width, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY,
                                    &desktop->window, &desktop->renderer) &&
        (fit || SDL_SetRenderLogicalPresentation(desktop->renderer, 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX)) &&
        set_fullscreen(desktop->window, fullscreen, width, height) &&
        (desktop->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL)) &&
        SDL_SetAudioStreamGain(desktop->audio, (float)volume / 100.0f) &&
        SDL_ResumeAudioStreamDevice(desktop->audio)) {
        return desktop;
    }
    fprintf(stderr, "Could not open the Saturn window or audio device: %s\n", SDL_GetError());
    saturn_desktop_close(desktop);
    return NULL;
}

void saturn_desktop_close(SaturnDesktop *desktop)
{
    for (unsigned port = 0; port < 2; ++port)
        if (desktop->pads[port])
            SDL_CloseGamepad(desktop->pads[port]);
    if (desktop->audio)
        SDL_DestroyAudioStream(desktop->audio);
    if (desktop->image)
        SDL_DestroyTexture(desktop->image);
    if (desktop->renderer)
        SDL_DestroyRenderer(desktop->renderer);
    if (desktop->window)
        SDL_DestroyWindow(desktop->window);
    SDL_Quit();
    free(desktop);
}

static void update_gamepads(SaturnDesktop *desktop, const SDL_Event *event)
{
    if (event->type == SDL_EVENT_GAMEPAD_REMOVED) {
        for (unsigned port = 0; port < 2; ++port) {
            SDL_Gamepad *pad = desktop->pads[port];
            if (pad && event->gdevice.which == SDL_GetGamepadID(pad)) {
                SDL_CloseGamepad(pad);
                desktop->pads[port] = NULL;
            }
        }
    }
    if (event->type == SDL_EVENT_GAMEPAD_ADDED) {
        for (unsigned port = 0; port < 2; ++port)
            if (desktop->pads[port] && event->gdevice.which == SDL_GetGamepadID(desktop->pads[port]))
                return;
        for (unsigned port = 0; port < 2; ++port) {
            if (!desktop->pads[port]) {
                desktop->pads[port] = SDL_OpenGamepad(event->gdevice.which);
                return;
            }
        }
    }
}

bool saturn_desktop_poll(SaturnDesktop *desktop, uint16_t buttons[2], bool *second_connected)
{
    static const struct { SDL_Scancode key; uint16_t mask; } keyboard[] = {
        {SDL_SCANCODE_UP, SATURN_PAD_UP}, {SDL_SCANCODE_DOWN, SATURN_PAD_DOWN},
        {SDL_SCANCODE_LEFT, SATURN_PAD_LEFT}, {SDL_SCANCODE_RIGHT, SATURN_PAD_RIGHT},
        {SDL_SCANCODE_RETURN, SATURN_PAD_START}, {SDL_SCANCODE_Z, SATURN_PAD_A},
        {SDL_SCANCODE_X, SATURN_PAD_B}, {SDL_SCANCODE_C, SATURN_PAD_C},
        {SDL_SCANCODE_A, SATURN_PAD_X}, {SDL_SCANCODE_S, SATURN_PAD_Y},
        {SDL_SCANCODE_D, SATURN_PAD_Z}, {SDL_SCANCODE_Q, SATURN_PAD_L},
        {SDL_SCANCODE_E, SATURN_PAD_R}
    };
    static const struct { SDL_GamepadButton button; uint16_t mask; } gamepad[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, SATURN_PAD_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, SATURN_PAD_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, SATURN_PAD_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SATURN_PAD_RIGHT},
        {SDL_GAMEPAD_BUTTON_START, SATURN_PAD_START}, {SDL_GAMEPAD_BUTTON_SOUTH, SATURN_PAD_A},
        {SDL_GAMEPAD_BUTTON_EAST, SATURN_PAD_B}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SATURN_PAD_C},
        {SDL_GAMEPAD_BUTTON_WEST, SATURN_PAD_X}, {SDL_GAMEPAD_BUTTON_NORTH, SATURN_PAD_Y},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SATURN_PAD_Z}
    };
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED ||
            (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_ESCAPE))
            return false;
        update_gamepads(desktop, &event);
    }
    buttons[0] = buttons[1] = 0;
    *second_connected = desktop->pads[1] != NULL;
    if (SDL_GetWindowFlags(desktop->window) & SDL_WINDOW_INPUT_FOCUS) {
        const bool *keys = SDL_GetKeyboardState(NULL);
        for (unsigned i = 0; i < sizeof(keyboard) / sizeof(*keyboard); ++i)
            if (keys[keyboard[i].key])
                buttons[0] |= keyboard[i].mask;
    }
    for (unsigned port = 0; port < 2; ++port) {
        SDL_Gamepad *pad = desktop->pads[port];
        if (!pad)
            continue;
        for (unsigned i = 0; i < sizeof(gamepad) / sizeof(*gamepad); ++i)
            if (SDL_GetGamepadButton(pad, gamepad[i].button))
                buttons[port] |= gamepad[i].mask;
        const int x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
        const int y = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (x < -12000) buttons[port] |= SATURN_PAD_LEFT;
        if (x > 12000) buttons[port] |= SATURN_PAD_RIGHT;
        if (y < -12000) buttons[port] |= SATURN_PAD_UP;
        if (y > 12000) buttons[port] |= SATURN_PAD_DOWN;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 12000) buttons[port] |= SATURN_PAD_L;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 12000) buttons[port] |= SATURN_PAD_R;
    }
    return true;
}

static void queue_audio(SaturnDesktop *desktop)
{
    if (desktop->sample_count && !desktop->audio_failed) {
        desktop->audio_failed = !SDL_PutAudioStreamData(desktop->audio, desktop->samples,
                                                        (int)(desktop->sample_count * 2 * sizeof(int16_t)));
        desktop->sample_count = 0;
    }
}

void saturn_desktop_audio(void *user, int16_t left, int16_t right)
{
    SaturnDesktop *desktop = user;
    if (desktop->audio_failed)
        return;
    if (desktop->sample_count == sizeof(desktop->samples) / (2 * sizeof(int16_t)))
        queue_audio(desktop);
    desktop->samples[desktop->sample_count * 2] = left;
    desktop->samples[desktop->sample_count * 2 + 1] = right;
    ++desktop->sample_count;
}

bool saturn_desktop_present(SaturnDesktop *desktop, const SaturnMachine *machine)
{
    unsigned width, height, native_width;
    int draw_width = 0, draw_height = 0;
    if (desktop->fit && !SDL_GetRenderOutputSize(desktop->renderer, &draw_width, &draw_height))
        return false;
    if (!saturn_runner_video(machine, (unsigned)draw_width, (unsigned)draw_height, desktop->rgb,
                             sizeof(desktop->rgb), &width, &height, &native_width)) {
        fputs("Cannot render the current Saturn video configuration\n", stderr);
        return false;
    }
    if (width != desktop->width || height != desktop->height) {
        if (desktop->image)
            SDL_DestroyTexture(desktop->image);
        desktop->width = width;
        desktop->height = height;
        desktop->image = SDL_CreateTexture(desktop->renderer, SDL_PIXELFORMAT_RGB24,
                                           SDL_TEXTUREACCESS_STREAMING, (int)width, (int)height);
        if (desktop->image)
            SDL_SetTextureScaleMode(desktop->image, SDL_SCALEMODE_NEAREST);
    }
    SDL_FRect viewport;
    const SDL_FRect *target = NULL;
    if (desktop->fit && draw_width > 0 && draw_height > 0) {
        const float aspect = (4.0f / 3.0f) * (float)width / (float)native_width;
        viewport.w = (float)draw_height * aspect;
        viewport.h = (float)draw_height;
        if (viewport.w > (float)draw_width) {
            viewport.w = (float)draw_width;
            viewport.h = (float)draw_width / aspect;
        }
        viewport.x = ((float)draw_width - viewport.w) * 0.5f;
        viewport.y = ((float)draw_height - viewport.h) * 0.5f;
        target = &viewport;
    }
    queue_audio(desktop);
    if (desktop->audio_failed || !desktop->image ||
        !SDL_UpdateTexture(desktop->image, NULL, desktop->rgb, (int)width * 3) ||
        !SDL_RenderClear(desktop->renderer) || !SDL_RenderTexture(desktop->renderer, desktop->image, NULL, target) ||
        !SDL_RenderPresent(desktop->renderer)) {
        fprintf(stderr, "Saturn frame presentation failed: %s\n", SDL_GetError());
        return false;
    }
    const uint64_t now = SDL_GetTicksNS();
    if (desktop->deadline > now)
        SDL_DelayPrecise(desktop->deadline - now);
    else
        desktop->deadline = now;
    desktop->deadline += UINT64_C(1000000000) * 1001 / 60000;
    return true;
}
