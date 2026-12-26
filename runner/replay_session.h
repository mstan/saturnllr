#ifndef SATURNLLR_REPLAY_SESSION_H
#define SATURNLLR_REPLAY_SESSION_H

#include "saturnllr/machine.h"
#include <stdio.h>

typedef struct {
    char battery[4096], pads[4096];
    char driver[24];
    FILE *viewports;
    bool fit;
    unsigned scale, samples, fine_lines;
} SaturnReplaySession;

bool saturn_replay_session_open(SaturnReplaySession *session, const char *directory, bool playback,
                                const char *exe, const uint8_t *bios, const SaturnDiscSource *disc);
bool saturn_replay_read_viewport(SaturnReplaySession *session, uint64_t field,
                                 unsigned *width, unsigned *height);
bool saturn_replay_record_viewport(SaturnReplaySession *session, uint64_t field,
                                   unsigned width, unsigned height, FILE *pads);
void saturn_replay_session_close(SaturnReplaySession *session);

#endif
