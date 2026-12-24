#include "desktop.h"
#include "saturnllr/perf.h"
#include "video.h"
#include "recomp_input.h"
#include "recomp_audio.h"
#include "retro_presentation/pacing.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "gpu_video.h"
#else
#include "present_layout.h"
#include "present_scale.h"
#endif

#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    AUDIO_RATE = 44100, AUDIO_FRAME_BYTES = 2 * sizeof(int16_t), AUDIO_BLOCK = 1024, AUDIO_PULL = 1024,
};
/* A stall that outlasted the bridge's bounded concealment and drained it
 * restarts behind a full startup cushion instead of underrunning while the
 * ratio servo catches up. */
#define AUDIO_DRAINED_MS 12.0

struct SaturnDesktop {
    SDL_Window *window;
#ifdef SATURNLLR_GPU_VIDEO
    SaturnGpuVideo *gpu;
    bool offscreen;
    unsigned interpolation_fps;
    RetroPresentationClock display;
#else
    SDL_Renderer *renderer;
    SDL_Texture *image;
    uint8_t rgb[SATURN_RUNNER_MAX_RGB];
    SaturnPresentScale scale;
    bool hard_scaling;
    unsigned width, height;
#endif
    /* Host audio delivery: the SDL stream belongs to the desktop; resampling
       to the device rate, the bounded ring, drift control and stall
       concealment come from recomp-audio-core. SCSP synthesis stays in the
       machine. Bridge access is serialized by the stream lock, which SDL also
       holds around the device callback. */
    SDL_AudioStream *audio;
    recomp_audio *bridge;
    int audio_rate;
    int16_t samples[AUDIO_BLOCK * 2];
    unsigned sample_count;
    int16_t pulled[AUDIO_PULL * 2];
    rab_stats past;
    uint64_t seen_underruns, recoveries;
    bool audio_failed;
    /* Field deadlines at the guest's own field period. */
    RetroFramePacer pacer;
    uint32_t field_clocks, field_hz;
    double field_ns;
    SDL_Gamepad *pads[2];
    SaturnDesktopInput input[SATURN_INPUT_PORTS];
    int draw_width, draw_height;
    bool initialized, fit, assigned_input;
};

static const uint16_t input_masks[SATURN_INPUT_BUTTONS] = {
    SATURN_PAD_UP, SATURN_PAD_DOWN, SATURN_PAD_LEFT, SATURN_PAD_RIGHT, SATURN_PAD_START,
    SATURN_PAD_A, SATURN_PAD_B, SATURN_PAD_C, SATURN_PAD_X, SATURN_PAD_Y, SATURN_PAD_Z,
    SATURN_PAD_L, SATURN_PAD_R
};

static const int direction_axes[] = {
    SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_LEFTY, 0), SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_LEFTY, 1),
    SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_LEFTX, 0), SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_LEFTX, 1)
};

static const int default_pad[SATURN_INPUT_BUTTONS] = {
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_UP), SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_DOWN),
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_LEFT), SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_RIGHT),
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_START), SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_SOUTH),
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_EAST), SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER),
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_WEST), SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_NORTH),
    SATURN_INPUT_PAD_BUTTON(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER),
    SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1), SATURN_INPUT_PAD_AXIS(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1)
};

void saturn_desktop_default_input(SaturnDesktopInput input[2])
{
    static const int keys[2][SATURN_INPUT_BUTTONS] = {
        {SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_RETURN,
         SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D,
         SDL_SCANCODE_Q, SDL_SCANCODE_E},
        {SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_ENTER,
         SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_PERIOD, SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_9,
         SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_DIVIDE, SDL_SCANCODE_KP_MULTIPLY}
    };
    for (unsigned port = 0; port < 2; ++port) {
        input[port] = (SaturnDesktopInput){.source = port == 0 ? SATURN_INPUT_KEYBOARD : SATURN_INPUT_NONE,
                                         .deadzone = 37, .order = 1};
        memcpy(input[port].keys, keys[port], sizeof(keys[port]));
        memcpy(input[port].pad, default_pad, sizeof(default_pad));
    }
}

static bool gamepad_guid_matches(SDL_JoystickID id, const char *guid)
{
    char actual[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), actual, sizeof(actual));
    return !SDL_strcasecmp(guid, actual);
}

bool saturn_desktop_remember_gamepad(SaturnDesktopInput *port, uint32_t id)
{
    if (!id)
        return false;
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof(guid));
    int count;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    unsigned order = 0;
    bool found = false;
    for (int i = 0; ids && i < count; ++i) {
        if (gamepad_guid_matches(ids[i], guid))
            ++order;
        if (ids[i] == id) {
            memcpy(port->guid, guid, sizeof(guid));
            port->order = order;
            port->instance = id;
            found = true;
            break;
        }
    }
    SDL_free(ids);
    return found;
}

void saturn_desktop_find_gamepads(const SaturnDesktopInput input[2], uint32_t selected[2])
{
    int count;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    selected[0] = selected[1] = 0;
    for (unsigned port = 0; port < 2; ++port) {
        const SaturnDesktopInput *binding = &input[port];
        if (binding->source != SATURN_INPUT_GAMEPAD || !binding->instance)
            continue;
        for (int i = 0; ids && i < count; ++i)
            if (ids[i] == binding->instance && ids[i] != selected[port ^ 1] &&
                gamepad_guid_matches(ids[i], binding->guid)) {
                selected[port] = ids[i];
                break;
            }
    }
    for (unsigned port = 0; port < 2; ++port) {
        const SaturnDesktopInput *binding = &input[port];
        if (binding->source != SATURN_INPUT_GAMEPAD || selected[port] || !binding->guid[0])
            continue;
        unsigned order = 0;
        for (int i = 0; ids && i < count; ++i)
            if (gamepad_guid_matches(ids[i], binding->guid) && ++order == binding->order) {
                if (ids[i] != selected[port ^ 1])
                    selected[port] = ids[i];
                break;
            }
    }
    SDL_free(ids);
}

static void refresh_assigned_gamepads(SaturnDesktop *desktop)
{
    uint32_t desired[2];
    saturn_desktop_find_gamepads(desktop->input, desired);
    for (unsigned port = 0; port < 2; ++port) {
        SDL_Gamepad *pad = desktop->pads[port];
        if (pad && SDL_GetGamepadID(pad) == desired[port])
            continue;
        if (pad) SDL_CloseGamepad(pad);
        desktop->pads[port] = desired[port] ? SDL_OpenGamepad(desired[port]) : NULL;
        desktop->input[port].instance = desired[port];
    }
}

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

static void SDLCALL audio_requested(void *user, SDL_AudioStream *stream, int additional, int total)
{
    (void)total;
    SaturnDesktop *desktop = user;
    /* SDL holds the stream lock here, serializing the pull with every
       emulation-thread bridge operation. The stream input is already at the
       device rate, so SDL converts only the sample format. */
    for (int frames = additional / (int)AUDIO_FRAME_BYTES; frames > 0;) {
        const int count = frames < AUDIO_PULL ? frames : AUDIO_PULL;
        recomp_audio_pull(desktop->bridge, desktop->pulled, count);
        if (!SDL_PutAudioStreamData(stream, desktop->pulled, count * (int)AUDIO_FRAME_BYTES))
            return;
        frames -= count;
    }
}

static bool open_audio(SaturnDesktop *desktop, unsigned volume)
{
    SDL_AudioSpec device;
    int device_frames;
    if (!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &device, &device_frames))
        return false;
    rab_config config;
    rab_config_defaults(&config);
    /* Bounded concealment before fading: a developer review pause or a long
       load must not loop the last audio indefinitely. */
    config.delivery_profile = RECOMP_AUDIO_GBA;
    config.channels = 2;
    config.source_rate = AUDIO_RATE;
    config.host_rate = device.freq;
    desktop->bridge = recomp_audio_create(&config);
    if (!desktop->bridge)
        return SDL_SetError("The shared audio bridge refused %d Hz to %d Hz", AUDIO_RATE, device.freq);
    desktop->audio_rate = device.freq;
    const SDL_AudioSpec spec = {.format = SDL_AUDIO_S16, .channels = 2, .freq = device.freq};
    return (desktop->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
                                                       audio_requested, desktop)) &&
           SDL_SetAudioStreamGain(desktop->audio, (float)volume / 100.0f) &&
           SDL_ResumeAudioStreamDevice(desktop->audio);
}

SaturnDesktop *saturn_desktop_open(const char *title, bool fit, bool hard_scaling, unsigned scale,
                                   unsigned fullscreen, unsigned volume, const SaturnDesktopInput input[2],
                                   SaturnGpuVideo *gpu, bool hidden, unsigned interpolation_fps)
{
    SaturnDesktop *desktop = calloc(1, sizeof(*desktop));
    if (!desktop)
        return NULL;
    desktop->fit = fit;
#ifndef SATURNLLR_GPU_VIDEO
    desktop->hard_scaling = hard_scaling;
#else
    (void)hard_scaling; /* The GPU presenter has its own. */
#endif
    desktop->assigned_input = input != NULL;
    if (input) memcpy(desktop->input, input, sizeof(desktop->input));
    else saturn_desktop_default_input(desktop->input);
    SDL_SetMainReady();
    const int height = 240 * (int)scale;
    const int width = height * (fit ? 16 : 12) / 9;
    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (hidden)
        window_flags |= SDL_WINDOW_HIDDEN | SDL_WINDOW_NOT_FOCUSABLE;
    desktop->initialized = SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD);
#ifdef SATURNLLR_GPU_VIDEO
    desktop->gpu = gpu;
    desktop->offscreen = hidden;
    desktop->interpolation_fps = interpolation_fps;
    if (desktop->initialized &&
        (desktop->window = SDL_CreateWindow(title, width, height, window_flags)) &&
        (hidden || saturn_gpu_video_attach(gpu, desktop->window)) &&
#else
    (void)gpu;
    (void)interpolation_fps;
    if (desktop->initialized &&
        SDL_CreateWindowAndRenderer(title, width, height, window_flags,
                                    &desktop->window, &desktop->renderer) &&
#endif
        set_fullscreen(desktop->window, fullscreen, width, height) && open_audio(desktop, volume)) {
        if (desktop->assigned_input) refresh_assigned_gamepads(desktop);
        return desktop;
    }
    fprintf(stderr, "Could not open the Saturn window or audio device: %s\n", SDL_GetError());
    saturn_desktop_close(desktop);
    return NULL;
}

static void accumulate_audio(SaturnDesktop *desktop)
{
    rab_stats now;
    recomp_audio_stats(desktop->bridge, &now);
    desktop->past.pushed_frames += now.pushed_frames;
    desktop->past.pulled_frames += now.pulled_frames;
    desktop->past.underrun_events += now.underrun_events;
    desktop->past.overflow_drops += now.overflow_drops;
    desktop->past.stretch_frames += now.stretch_frames;
    desktop->past.stretch_events += now.stretch_events;
}

SaturnDesktopAudioStats saturn_desktop_stop_audio(SaturnDesktop *desktop)
{
    SaturnDesktopAudioStats stats = {.device_hz = desktop->audio_rate, .recoveries = desktop->recoveries};
    if (desktop->audio && SDL_LockAudioStream(desktop->audio)) {
        accumulate_audio(desktop);
        stats.fill_ms = recomp_audio_fill_ms(desktop->bridge);
        SDL_UnlockAudioStream(desktop->audio);
    }
    stats.pushed_frames = desktop->past.pushed_frames;
    stats.pulled_frames = desktop->past.pulled_frames;
    stats.underruns = desktop->past.underrun_events;
    stats.overflow_drops = desktop->past.overflow_drops;
    stats.stretch_events = desktop->past.stretch_events;
    stats.stretch_frames = desktop->past.stretch_frames;
    SDL_DestroyAudioStream(desktop->audio);
    desktop->audio = NULL;
    return stats;
}

void saturn_desktop_close(SaturnDesktop *desktop)
{
    for (unsigned port = 0; port < 2; ++port)
        if (desktop->pads[port])
            SDL_CloseGamepad(desktop->pads[port]);
    /* Stop the device callback before releasing the bridge it reads. */
    if (desktop->audio)
        SDL_DestroyAudioStream(desktop->audio);
    recomp_audio_destroy(desktop->bridge);
#ifdef SATURNLLR_GPU_VIDEO
    saturn_gpu_video_detach(desktop->gpu);
#else
    if (desktop->image)
        SDL_DestroyTexture(desktop->image);
    saturn_present_scale_free(&desktop->scale);
    if (desktop->renderer)
        SDL_DestroyRenderer(desktop->renderer);
#endif
    if (desktop->window)
        SDL_DestroyWindow(desktop->window);
    if (desktop->initialized)
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD);
    free(desktop);
}

static void update_gamepads(SaturnDesktop *desktop, const SDL_Event *event)
{
    if (desktop->assigned_input) {
        if (event->type == SDL_EVENT_GAMEPAD_ADDED || event->type == SDL_EVENT_GAMEPAD_REMOVED)
            refresh_assigned_gamepads(desktop);
        return;
    }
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

static ri_device gamepad_snapshot(SDL_Gamepad *pad)
{
    _Static_assert(SDL_GAMEPAD_BUTTON_COUNT <= 31, "Shared button snapshot must cover SDL buttons");
    _Static_assert(SDL_GAMEPAD_AXIS_COUNT <= RI_MAX_AXES, "Shared snapshot must cover SDL axes");
    ri_device snapshot = {0};
    if (pad) {
        for (unsigned button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; ++button)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)button))
                snapshot.buttons |= 1u << button;
        for (unsigned axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; ++axis)
            snapshot.axes[axis] = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)axis);
    }
    return snapshot;
}

bool saturn_desktop_poll(SaturnDesktop *desktop, uint16_t buttons[2], bool connected[2])
{
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED ||
            (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_ESCAPE))
            return false;
        update_gamepads(desktop, &event);
    }
    const bool focused = (SDL_GetWindowFlags(desktop->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    int key_count;
    const bool *keys = SDL_GetKeyboardState(&key_count);
    for (unsigned port = 0; port < 2; ++port) {
        const SaturnDesktopInput *input = &desktop->input[port];
        SDL_Gamepad *pad = desktop->pads[port];
        const ri_device snapshot = gamepad_snapshot(pad);
        const bool keyboard = desktop->assigned_input ? input->source == SATURN_INPUT_KEYBOARD : port == 0;
        const int threshold = desktop->assigned_input ? input->deadzone * 32767 / 100 : 12000;
        buttons[port] = 0;
        connected[port] = keyboard || pad != NULL;
        for (unsigned button = 0; button < SATURN_INPUT_BUTTONS; ++button) {
            const int key = input->keys[button], binding = input->pad[button];
            if ((keyboard && focused && keys && key > 0 && key < key_count && keys[key]) ||
                (pad && (ri_binding_held(&snapshot, (uint32_t)binding, threshold) ||
                         (button < sizeof(direction_axes) / sizeof(*direction_axes) && binding == default_pad[button] &&
                          ri_binding_held(&snapshot, (uint32_t)direction_axes[button], threshold)))))
                buttons[port] |= input_masks[button];
        }
    }
    return true;
}

/* Move the machine's native 44.1 kHz PCM into the shared bridge. */
static void deliver_audio(SaturnDesktop *desktop)
{
    if (!desktop->sample_count || desktop->audio_failed)
        return;
    if (!SDL_LockAudioStream(desktop->audio)) {
        desktop->audio_failed = true;
        return;
    }
    rab_stats now;
    recomp_audio_stats(desktop->bridge, &now);
    if (now.underrun_events != desktop->seen_underruns) {
        desktop->seen_underruns = now.underrun_events;
        if (recomp_audio_fill_ms(desktop->bridge) < AUDIO_DRAINED_MS) {
            accumulate_audio(desktop);
            recomp_audio_reset(desktop->bridge);
            desktop->seen_underruns = 0;
            ++desktop->recoveries;
        }
    }
    recomp_audio_push(desktop->bridge, desktop->samples, (int)desktop->sample_count);
    SDL_UnlockAudioStream(desktop->audio);
    desktop->sample_count = 0;
}

void saturn_desktop_audio(void *user, int16_t left, int16_t right)
{
    SaturnDesktop *desktop = user;
    if (desktop->sample_count == AUDIO_BLOCK)
        deliver_audio(desktop);
    if (desktop->audio_failed)
        return;
    desktop->samples[desktop->sample_count * 2] = left;
    desktop->samples[desktop->sample_count * 2 + 1] = right;
    ++desktop->sample_count;
}

static void wait_until(uint64_t deadline)
{
    const uint64_t now = SDL_GetTicksNS();
    if (deadline > now)
        SDL_DelayPrecise(deadline - now);
}

/* Present at the guest's exact rational field rate. A full field overrun
   starts a fresh cadence rather than a burst of catch-up fields. */
static bool pace_field(SaturnDesktop *desktop, const SaturnMachine *machine)
{
    uint32_t clocks, hz;
    saturn_machine_field_period(machine, &clocks, &hz);
    if (clocks != desktop->field_clocks || hz != desktop->field_hz) {
        if (!retro_frame_pacer_init_ratio(&desktop->pacer, SDL_NS_PER_SECOND, clocks, hz))
            return SDL_SetError("Unrepresentable Saturn field period %u/%u", (unsigned)clocks, (unsigned)hz);
        desktop->field_clocks = clocks;
        desktop->field_hz = hz;
        desktop->field_ns = (double)clocks * (double)SDL_NS_PER_SECOND / (double)hz;
    }
    const uint64_t start = retro_frame_pacer_deadline(&desktop->pacer, SDL_GetTicksNS());
#ifdef SATURNLLR_GPU_VIDEO
    if (desktop->interpolation_fps) {
        /* Display deadlines inside this field; each presents the motion
           estimate at its phase between the previous and current field. */
        retro_presentation_clock_begin(&desktop->display, SDL_NS_PER_SECOND,
                                       (double)desktop->interpolation_fps, start);
        uint64_t at;
        double phase;
        bool presented = false;
        while (retro_presentation_clock_next(&desktop->display, start, desktop->field_ns, &at, &phase)) {
            wait_until(at);
            if (!saturn_gpu_video_present_motion(desktop->gpu, machine, (float)phase, desktop->offscreen))
                return false;
            presented = true;
        }
        if (!presented) {
            wait_until(start);
            return saturn_gpu_video_present_motion(desktop->gpu, machine, 1.0f, desktop->offscreen);
        }
        return true;
    }
#else
    (void)machine;
#endif
    wait_until(start);
    return true;
}

bool saturn_desktop_video_target(SaturnDesktop *desktop, unsigned *width, unsigned *height)
{
    if (!desktop->fit)
        return true;
#ifdef SATURNLLR_GPU_VIDEO
    if (!SDL_GetWindowSizeInPixels(desktop->window, &desktop->draw_width, &desktop->draw_height))
#else
    if (!SDL_GetRenderOutputSize(desktop->renderer, &desktop->draw_width, &desktop->draw_height))
#endif
        return false;
    *width = (unsigned)desktop->draw_width;
    *height = (unsigned)desktop->draw_height;
    return true;
}

bool saturn_desktop_present(SaturnDesktop *desktop, const SaturnMachine *machine)
{
    uint64_t start = saturn_perf_now();
    deliver_audio(desktop);
    saturn_machine_perf_frontend(machine, SATURN_PERF_AUDIO_DELIVERY, saturn_perf_now() - start);
    if (desktop->audio_failed) {
        fprintf(stderr, "Could not deliver Saturn audio: %s\n", SDL_GetError());
        return false;
    }
#ifdef SATURNLLR_GPU_VIDEO
    const bool presented = desktop->interpolation_fps ? saturn_gpu_video_prepare_motion(desktop->gpu, machine) :
                           desktop->offscreen ? saturn_gpu_video_render(desktop->gpu, machine) :
                                                saturn_gpu_video_present(desktop->gpu, machine);
#else
    unsigned width, height, native_width;
    if (!saturn_runner_video(machine, desktop->rgb,
                             sizeof(desktop->rgb), &width, &height, &native_width)) {
        fputs("Cannot render the current Saturn video configuration\n", stderr);
        return false;
    }
    start = saturn_perf_now();
    int draw_width = 0, draw_height = 0;
    const bool sized = SDL_GetRenderOutputSize(desktop->renderer, &draw_width, &draw_height);
    const SaturnPresentRect layout = saturn_present_layout(draw_width, draw_height, width, native_width);
    /* Even dots are made at the size they are shown. SDL repeats the picture's pixels for hard ones. */
    const bool even = !desktop->hard_scaling && layout.width > 0 && layout.height > 0;
    const unsigned image_width = even ? (unsigned)layout.width : width, image_height = even ? (unsigned)layout.height : height;
    if (image_width != desktop->width || image_height != desktop->height) {
        if (desktop->image)
            SDL_DestroyTexture(desktop->image);
        desktop->width = image_width;
        desktop->height = image_height;
        desktop->image = SDL_CreateTexture(desktop->renderer, SDL_PIXELFORMAT_RGB24,
                                           SDL_TEXTUREACCESS_STREAMING, (int)image_width, (int)image_height);
        if (desktop->image)
            SDL_SetTextureScaleMode(desktop->image, SDL_SCALEMODE_NEAREST);
    }
    bool uploaded = desktop->image != NULL;
    void *pixels;
    int pitch;
    if (uploaded && even) {
        uploaded = SDL_LockTexture(desktop->image, NULL, &pixels, &pitch);
        if (uploaded) {
            uploaded = saturn_present_scale(&desktop->scale, desktop->rgb, width, height, pixels, (size_t)pitch,
                                            image_width, image_height) || SDL_OutOfMemory();
            SDL_UnlockTexture(desktop->image);
        }
    } else if (uploaded) {
        uploaded = SDL_UpdateTexture(desktop->image, NULL, desktop->rgb, (int)width * 3);
    }
    saturn_machine_perf_frontend(machine, SATURN_PERF_UPLOAD, saturn_perf_now() - start);
    const SDL_FRect target = {(float)layout.x, (float)layout.y, (float)layout.width, (float)layout.height};
    start = saturn_perf_now();
    const bool presented = uploaded && sized && SDL_RenderClear(desktop->renderer) &&
                           (layout.width <= 0 || SDL_RenderTexture(desktop->renderer, desktop->image, NULL, &target)) &&
                           SDL_RenderPresent(desktop->renderer);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PRESENT, saturn_perf_now() - start);
#endif
    if (!presented) {
        fprintf(stderr, "Saturn frame presentation failed: %s\n", SDL_GetError());
        return false;
    }
    start = saturn_perf_now();
    const bool paced = pace_field(desktop, machine);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PACING, saturn_perf_now() - start);
    if (paced)
        return true;
    fprintf(stderr, "Could not pace Saturn fields: %s\n", SDL_GetError());
    return false;
}
