#ifndef SATURNLLR_DESKTOP_H
#define SATURNLLR_DESKTOP_H

#include "saturnllr/machine.h"

typedef struct SaturnDesktop SaturnDesktop;

SaturnDesktop *saturn_desktop_open(const char *title, bool fit, unsigned scale,
                                  unsigned fullscreen, unsigned volume);
void saturn_desktop_close(SaturnDesktop *desktop);
bool saturn_desktop_poll(SaturnDesktop *desktop, uint16_t buttons[2], bool *second_connected);
bool saturn_desktop_present(SaturnDesktop *desktop, const SaturnMachine *machine);
void saturn_desktop_audio(void *user, int16_t left, int16_t right);

#endif
