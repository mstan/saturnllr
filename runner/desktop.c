#include "desktop.h"
#include "saturnllr/perf.h"
#include "video.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "gpu_video.h"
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
    AUDIO_RATE = 44100, AUDIO_FRAME_BYTES = 2 * sizeof(int16_t), AUDIO_VIDEO_FRAME = 738,
    AUDIO_LEAD = 4 * AUDIO_VIDEO_FRAME,
    AUDIO_OVERLAP = 256, AUDIO_SEARCH = 72, AUDIO_STRETCH_CAPACITY = 2048,
};

struct SaturnDesktop {
    SDL_Window *window;
#ifdef SATURNLLR_GPU_VIDEO
    SaturnGpuVideo *gpu;
    bool offscreen;
    uint64_t present_interval, next_present;
#else
    SDL_Renderer *renderer;
    SDL_Texture *image;
    uint8_t rgb[SATURN_RUNNER_MAX_RGB];
    unsigned width, height;
#endif
    SDL_AudioStream *audio;
    SDL_Gamepad *pads[2];
    SaturnDesktopInput input[SATURN_INPUT_PORTS];
    int16_t samples[1024 * 2];
#ifndef SATURNLLR_BLOCK_AUDIO
    int16_t stretch_input[AUDIO_STRETCH_CAPACITY][2];
    int16_t stretch_tail[AUDIO_OVERLAP][2];
    unsigned stretch_count;
    double stretch_position;
#endif
    double audio_rate;
    double minimum_rate;
    uint64_t stretched_fields;
    SDL_AtomicInt audio_underruns;
    uint64_t last_audio_frame, pacing_delay;
    unsigned sample_count, produced_samples;
    unsigned audio_period;
    int draw_width, draw_height;
    uint64_t deadline;
    bool initialized, audio_started, audio_failed, stretch_ready, fit, assigned_input;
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
    (void)stream;
    (void)total;
    SaturnDesktop *desktop = user;
    if (additional > 0)
        SDL_AddAtomicInt(&desktop->audio_underruns, 1);
}

SaturnDesktop *saturn_desktop_open(const char *title, bool fit, unsigned scale,
                                   unsigned fullscreen, unsigned volume, const SaturnDesktopInput input[2],
                                   SaturnGpuVideo *gpu, bool hidden, unsigned interpolation_fps)
{
    SaturnDesktop *desktop = calloc(1, sizeof(*desktop));
    if (!desktop)
        return NULL;
    desktop->fit = fit;
    desktop->minimum_rate = 1.0;
    desktop->assigned_input = input != NULL;
    if (input) memcpy(desktop->input, input, sizeof(desktop->input));
    else saturn_desktop_default_input(desktop->input);
    SDL_SetMainReady();
    const SDL_AudioSpec spec = {.format = SDL_AUDIO_S16, .channels = 2, .freq = AUDIO_RATE};
    SDL_AudioSpec device_spec;
    int device_frames;
    const int height = 240 * (int)scale;
    const int width = height * (fit ? 16 : 12) / 9;
    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (hidden)
        window_flags |= SDL_WINDOW_HIDDEN | SDL_WINDOW_NOT_FOCUSABLE;
    desktop->initialized = SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD);
#ifdef SATURNLLR_GPU_VIDEO
    desktop->gpu = gpu;
    desktop->offscreen = hidden;
    desktop->present_interval = interpolation_fps ? SDL_NS_PER_SECOND / interpolation_fps : 0;
    if (desktop->initialized &&
        (desktop->window = SDL_CreateWindow(title, width, height, window_flags)) &&
        (hidden || saturn_gpu_video_attach(gpu, desktop->window)) &&
#else
    (void)gpu;
    (void)interpolation_fps;
    if (desktop->initialized &&
        SDL_CreateWindowAndRenderer(title, width, height, window_flags,
                                    &desktop->window, &desktop->renderer) &&
        (fit || SDL_SetRenderLogicalPresentation(desktop->renderer, 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX)) &&
#endif
        set_fullscreen(desktop->window, fullscreen, width, height) &&
        (desktop->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL)) &&
        SDL_SetAudioStreamGetCallback(desktop->audio, audio_requested, desktop) &&
        SDL_SetAudioStreamGain(desktop->audio, (float)volume / 100.0f) &&
        SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(desktop->audio), &device_spec, &device_frames)) {
        desktop->audio_period = (unsigned)(((uint64_t)device_frames * AUDIO_RATE + device_spec.freq - 1) /
                                           device_spec.freq);
        if (desktop->assigned_input) refresh_assigned_gamepads(desktop);
        return desktop;
    }
    fprintf(stderr, "Could not open the Saturn window or audio device: %s\n", SDL_GetError());
    saturn_desktop_close(desktop);
    return NULL;
}

SaturnDesktopAudioStats saturn_desktop_stop_audio(SaturnDesktop *desktop)
{
    SDL_DestroyAudioStream(desktop->audio);
    desktop->audio = NULL;
    return (SaturnDesktopAudioStats){
        desktop->minimum_rate, desktop->stretched_fields, (unsigned)SDL_GetAtomicInt(&desktop->audio_underruns)
    };
}

void saturn_desktop_close(SaturnDesktop *desktop)
{
    for (unsigned port = 0; port < 2; ++port)
        if (desktop->pads[port])
            SDL_CloseGamepad(desktop->pads[port]);
    if (desktop->audio)
        SDL_DestroyAudioStream(desktop->audio);
#ifdef SATURNLLR_GPU_VIDEO
    saturn_gpu_video_detach(desktop->gpu);
#else
    if (desktop->image)
        SDL_DestroyTexture(desktop->image);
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

static bool gamepad_pressed(SDL_Gamepad *pad, int binding, int threshold)
{
    if (binding > 0 && binding <= SDL_GAMEPAD_BUTTON_COUNT)
        return SDL_GetGamepadButton(pad, (SDL_GamepadButton)(binding - 1));
    if (binding >= 100 && binding < 100 + SDL_GAMEPAD_AXIS_COUNT * 2) {
        const int axis = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)((binding - 100) / 2));
        return ((binding - 100) & 1) ? axis > threshold : axis < -threshold;
    }
    if (binding > 1000) {
        const unsigned mask = (unsigned)(binding - 1000);
        for (unsigned button = 0; button < SDL_GAMEPAD_BUTTON_COUNT && button < 31; ++button)
            if ((mask & (1u << button)) && !SDL_GetGamepadButton(pad, (SDL_GamepadButton)button))
                return false;
        return (mask >> (SDL_GAMEPAD_BUTTON_COUNT < 31 ? SDL_GAMEPAD_BUTTON_COUNT : 31)) == 0;
    }
    return false;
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
        const bool keyboard = desktop->assigned_input ? input->source == SATURN_INPUT_KEYBOARD : port == 0;
        const int threshold = desktop->assigned_input ? input->deadzone * 32767 / 100 : 12000;
        buttons[port] = 0;
        connected[port] = keyboard || pad != NULL;
        for (unsigned button = 0; button < SATURN_INPUT_BUTTONS; ++button) {
            const int key = input->keys[button], binding = input->pad[button];
            if ((keyboard && focused && keys && key > 0 && key < key_count && keys[key]) ||
                (pad && (gamepad_pressed(pad, binding, threshold) ||
                         (button < sizeof(direction_axes) / sizeof(*direction_axes) && binding == default_pad[button] &&
                          gamepad_pressed(pad, direction_axes[button], threshold)))))
                buttons[port] |= input_masks[button];
        }
    }
    return true;
}

#ifdef SATURNLLR_BLOCK_AUDIO
static void queue_audio(SaturnDesktop *desktop, double rate)
{
    (void)rate;
    if (!desktop->sample_count || desktop->audio_failed)
        return;
    if (!SDL_PutAudioStreamData(desktop->audio, desktop->samples, (int)(desktop->sample_count * AUDIO_FRAME_BYTES))) {
        desktop->audio_failed = true;
        return;
    }
    desktop->sample_count = 0;
}
#else
static unsigned align_audio(const SaturnDesktop *desktop, unsigned center, double rate)
{
    if (rate >= 0.999 || !desktop->stretch_ready)
        return center;
    const unsigned first = center > AUDIO_SEARCH ? center - AUDIO_SEARCH : 0;
    const unsigned last = center + AUDIO_SEARCH;
    unsigned selected = center;
    double best = 0.0;
    for (unsigned start = first; start <= last; start += 3) {
        int64_t cross = 0, energy = 0;
        for (unsigned i = 0; i < AUDIO_OVERLAP; i += 4) {
            const int sample = desktop->stretch_input[start + i][0] + desktop->stretch_input[start + i][1];
            const int tail = desktop->stretch_tail[i][0] + desktop->stretch_tail[i][1];
            cross += (int64_t)sample * tail;
            energy += (int64_t)sample * sample;
        }
        const double quality = cross > 0 && energy ? (double)cross * (double)cross / (double)energy : 0.0;
        if (quality > best) {
            best = quality;
            selected = start;
        }
    }
    return selected;
}

static void queue_audio(SaturnDesktop *desktop, double rate)
{
    if (!desktop->sample_count || desktop->audio_failed)
        return;
    if (desktop->stretch_count + desktop->sample_count > AUDIO_STRETCH_CAPACITY) {
        desktop->audio_failed = true;
        return;
    }
    memcpy(desktop->stretch_input + desktop->stretch_count, desktop->samples,
           desktop->sample_count * AUDIO_FRAME_BYTES);
    desktop->stretch_count += desktop->sample_count;
    desktop->sample_count = 0;

    /* Overlap at the best waveform match. A full-speed hop reuses the same
       samples on either side of the overlap and leaves their pitch and timing intact. */
    unsigned center = (unsigned)desktop->stretch_position;
    while (center + AUDIO_SEARCH + 2 * AUDIO_OVERLAP <= desktop->stretch_count) {
        int16_t out[AUDIO_OVERLAP][2];
        const unsigned start = align_audio(desktop, center, rate);
        if (!desktop->stretch_ready) {
            memcpy(out, desktop->stretch_input + start, sizeof(out));
            desktop->stretch_ready = true;
        } else {
            for (unsigned i = 0; i < AUDIO_OVERLAP; ++i)
                for (unsigned channel = 0; channel < 2; ++channel) {
                    const int from = desktop->stretch_tail[i][channel];
                    const int to = desktop->stretch_input[start + i][channel];
                    out[i][channel] = (int16_t)((from * (int)(AUDIO_OVERLAP - i) + to * (int)i) / AUDIO_OVERLAP);
                }
        }
        memcpy(desktop->stretch_tail, desktop->stretch_input + start + AUDIO_OVERLAP, sizeof(desktop->stretch_tail));
        if (!SDL_PutAudioStreamData(desktop->audio, out, sizeof(out))) {
            desktop->audio_failed = true;
            return;
        }
        desktop->stretch_position += rate * AUDIO_OVERLAP;
        center = (unsigned)desktop->stretch_position;
    }
    const unsigned discard = center > AUDIO_SEARCH ? center - AUDIO_SEARCH : 0;
    desktop->stretch_position -= discard;
    desktop->stretch_count -= discard;
    memmove(desktop->stretch_input, desktop->stretch_input + discard,
            desktop->stretch_count * AUDIO_FRAME_BYTES);
}
#endif

void saturn_desktop_audio(void *user, int16_t left, int16_t right)
{
    SaturnDesktop *desktop = user;
    if (desktop->audio_failed)
        return;
    if (desktop->sample_count == sizeof(desktop->samples) / (2 * sizeof(int16_t)))
        queue_audio(desktop, desktop->audio_rate > 0.0 ? desktop->audio_rate : 1.0);
    desktop->samples[desktop->sample_count * 2] = left;
    desktop->samples[desktop->sample_count * 2 + 1] = right;
    ++desktop->sample_count;
    ++desktop->produced_samples;
}

static uint64_t audio_duration(unsigned samples)
{
    return UINT64_C(1000000000) * samples / AUDIO_RATE;
}

static double playback_rate(SaturnDesktop *desktop)
{
#ifdef SATURNLLR_BLOCK_AUDIO
    (void)desktop;
    return 1.0;
#else
    const uint64_t now = SDL_GetTicksNS();
    if (!desktop->last_audio_frame)
        desktop->audio_rate = 1.0;
    else if (now > desktop->last_audio_frame) {
        const int bytes = SDL_GetAudioStreamQueued(desktop->audio);
        const double queued = bytes > 0 ? (double)bytes / AUDIO_FRAME_BYTES : 0.0;
        const double lead = desktop->audio_period + AUDIO_LEAD;
        const uint64_t elapsed = now - desktop->last_audio_frame;
        /* Waiting for buffered audio to drain is pacing, so exclude that
           time when estimating the speed the host can actually sustain. */
        const uint64_t active = elapsed > desktop->pacing_delay ? elapsed - desktop->pacing_delay : elapsed;
        const double ingress = (double)audio_duration(desktop->produced_samples) /
                               (double)active;
        /* Queue feedback handles device jitter while the frame-to-frame
           supply estimate also detects sustained slowdown. */
        double desired = ingress + (queued - lead) / (4.0 * lead);
        if (desired > 1.0) desired = 1.0;
        if (desired < 0.28) desired = 0.28;
        const double response = desired < desktop->audio_rate && queued < lead ? 0.4 : 0.12;
        desktop->audio_rate += (desired - desktop->audio_rate) * response;
        if (desktop->audio_rate > 0.997)
            desktop->audio_rate = 1.0;
    }
    desktop->last_audio_frame = now;
    return desktop->audio_rate;
#endif
}

static bool pace_audio(SaturnDesktop *desktop, const SaturnMachine *machine)
{
    desktop->pacing_delay = 0;
    const unsigned produced = desktop->produced_samples;
    desktop->produced_samples = 0;
    const int bytes = SDL_GetAudioStreamQueued(desktop->audio);
    if (bytes < 0)
        return false;
    const unsigned queued = (unsigned)bytes / AUDIO_FRAME_BYTES;
    const unsigned lead = desktop->audio_period + AUDIO_LEAD;
    if (!desktop->audio_started) {
        if (queued < lead) {
#ifdef SATURNLLR_GPU_VIDEO
            if (desktop->present_interval)
                return saturn_gpu_video_present_motion(desktop->gpu, machine, 1.0f, desktop->offscreen);
#endif
            return true;
        }
        if (!SDL_ResumeAudioStreamDevice(desktop->audio))
            return false;
        desktop->audio_started = true;
    }

    const uint64_t now = SDL_GetTicksNS();
    const uint64_t duration = audio_duration(produced ? produced : AUDIO_VIDEO_FRAME);
    if (!desktop->deadline || desktop->deadline + audio_duration(lead) < now)
        desktop->deadline = now;
    desktop->deadline += duration;
    const unsigned low = desktop->audio_period + AUDIO_VIDEO_FRAME;
    const unsigned high = lead + desktop->audio_period;
    /* Use the PCM clock for the normal cadence. The reserve absorbs late
       frames, and the high-water mark bounds playback latency. */
    if (queued < low)
        desktop->deadline = now;
    else if (queued > high) {
        const uint64_t drain = now + audio_duration(queued - high);
        if (desktop->deadline < drain)
            desktop->deadline = drain;
    }
#ifdef SATURNLLR_GPU_VIDEO
    if (desktop->present_interval) {
        uint64_t tick = SDL_GetTicksNS();
        if (!desktop->next_present || desktop->next_present + desktop->present_interval < tick)
            desktop->next_present = tick;
        const uint64_t field_start = desktop->deadline > duration ? desktop->deadline - duration : 0;
        bool presented = false;
        while (desktop->next_present < desktop->deadline && tick < desktop->deadline) {
            if (desktop->next_present > tick) {
                const uint64_t wait = desktop->next_present - tick;
                SDL_DelayPrecise(wait);
                desktop->pacing_delay += wait;
            }
            tick = SDL_GetTicksNS();
            if (tick >= desktop->deadline)
                break;
            const float phase = tick > field_start ? (float)(tick - field_start) / (float)duration : 0.0f;
            if (!saturn_gpu_video_present_motion(desktop->gpu, machine, phase, desktop->offscreen))
                return false;
            presented = true;
            desktop->next_present += desktop->present_interval;
            tick = SDL_GetTicksNS();
        }
        if (!presented && tick >= desktop->deadline &&
            !saturn_gpu_video_present_motion(desktop->gpu, machine, 1.0f, desktop->offscreen))
            return false;
    }
#else
    (void)machine;
#endif
    const uint64_t after_present = SDL_GetTicksNS();
    if (desktop->deadline > after_present) {
        const uint64_t wait = desktop->deadline - after_present;
        desktop->pacing_delay += wait;
        SDL_DelayPrecise(wait);
    }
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
    const double rate = playback_rate(desktop);
    if (rate < 1.0) {
        ++desktop->stretched_fields;
        desktop->minimum_rate = SDL_min(desktop->minimum_rate, rate);
    }
    queue_audio(desktop, rate);
    saturn_machine_perf_frontend(machine, SATURN_PERF_STRETCH, saturn_perf_now() - start);
    if (desktop->audio_failed) {
        fprintf(stderr, "Could not queue Saturn audio: %s\n", SDL_GetError());
        return false;
    }
#ifdef SATURNLLR_GPU_VIDEO
    const bool presented = desktop->present_interval ? saturn_gpu_video_prepare_motion(desktop->gpu, machine) :
                           desktop->offscreen ? saturn_gpu_video_render(desktop->gpu, machine) :
                                                saturn_gpu_video_present(desktop->gpu, machine);
#else
    unsigned width, height, native_width;
    const int draw_width = desktop->draw_width, draw_height = desktop->draw_height;
    if (!saturn_runner_video(machine, desktop->rgb,
                             sizeof(desktop->rgb), &width, &height, &native_width)) {
        fputs("Cannot render the current Saturn video configuration\n", stderr);
        return false;
    }
    start = saturn_perf_now();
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
    const bool uploaded = desktop->image && SDL_UpdateTexture(desktop->image, NULL, desktop->rgb, (int)width * 3);
    saturn_machine_perf_frontend(machine, SATURN_PERF_UPLOAD, saturn_perf_now() - start);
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
    start = saturn_perf_now();
    const bool presented = uploaded && SDL_RenderClear(desktop->renderer) &&
                           SDL_RenderTexture(desktop->renderer, desktop->image, NULL, target) &&
                           SDL_RenderPresent(desktop->renderer);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PRESENT, saturn_perf_now() - start);
#endif
    if (!presented) {
        fprintf(stderr, "Saturn frame presentation failed: %s\n", SDL_GetError());
        return false;
    }
    start = saturn_perf_now();
    const bool paced = pace_audio(desktop, machine);
    saturn_machine_perf_frontend(machine, SATURN_PERF_PACING, saturn_perf_now() - start);
    if (paced)
        return true;
    fprintf(stderr, "Could not pace Saturn audio: %s\n", SDL_GetError());
    return false;
}
