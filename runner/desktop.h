#ifndef SATURNLLR_DESKTOP_H
#define SATURNLLR_DESKTOP_H

#include "saturnllr/machine.h"

typedef struct SaturnDesktop SaturnDesktop;
typedef struct SaturnGpuVideo SaturnGpuVideo;

/* Shared audio bridge counters, summed across drained-stall restarts. */
typedef struct {
    int device_hz;
    double fill_ms;
    uint64_t pushed_frames, pulled_frames, underruns, overflow_drops;
    uint64_t stretch_events, stretch_frames, recoveries;
} SaturnDesktopAudioStats;

enum { SATURN_INPUT_PORTS = 2, SATURN_INPUT_BUTTONS = 13 };
enum { SATURN_INPUT_NONE, SATURN_INPUT_KEYBOARD, SATURN_INPUT_GAMEPAD };
/* Bindings use SDL scancodes and recomp-ui's portable gamepad encoding. */
#define SATURN_INPUT_PAD_BUTTON(code) (1 + (code))
#define SATURN_INPUT_PAD_AXIS(code, positive) (100 + (code) * 2 + (positive))

typedef struct {
    int source, deadzone;
    int keys[SATURN_INPUT_BUTTONS], pad[SATURN_INPUT_BUTTONS];
    char guid[33];
    unsigned order;
    uint32_t instance;
} SaturnDesktopInput;

#ifdef __cplusplus
extern "C" {
#endif
void saturn_desktop_default_input(SaturnDesktopInput input[SATURN_INPUT_PORTS]);
/* Call these with SDL's gamepad subsystem initialized. IDs are live only. */
bool saturn_desktop_remember_gamepad(SaturnDesktopInput *port, uint32_t id);
void saturn_desktop_find_gamepads(const SaturnDesktopInput input[SATURN_INPUT_PORTS],
                                  uint32_t ids[SATURN_INPUT_PORTS]);
int saturn_runner_with_input(int argc, char **argv, const SaturnDesktopInput input[SATURN_INPUT_PORTS]);
SaturnDesktop *saturn_desktop_open(const char *title, bool fit, bool hard_scaling, unsigned scale,
                                   unsigned fullscreen, unsigned volume, const SaturnDesktopInput input[2],
                                   SaturnGpuVideo *gpu, bool hidden, unsigned interpolation_fps);
void saturn_desktop_close(SaturnDesktop *desktop);
bool saturn_desktop_poll(SaturnDesktop *desktop, uint16_t buttons[2], bool connected[2]);
bool saturn_desktop_present(SaturnDesktop *desktop, const SaturnMachine *machine);
bool saturn_desktop_video_target(SaturnDesktop *desktop, unsigned *width, unsigned *height);
void saturn_desktop_audio(void *user, int16_t left, int16_t right);
SaturnDesktopAudioStats saturn_desktop_stop_audio(SaturnDesktop *desktop);
#ifdef __cplusplus
}
#endif

#endif
