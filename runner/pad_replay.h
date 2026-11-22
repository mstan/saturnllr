#ifndef SATURNLLR_PAD_REPLAY_H
#define SATURNLLR_PAD_REPLAY_H

#include "saturnllr/machine.h"

#include <stdio.h>

typedef struct {
    const SaturnMachine *machine;
    FILE *input, *output;
    SaturnDigitalPad last[2];
    bool failed, strict, optional_output;
} SaturnPadReplay;

bool saturn_pad_replay_open(SaturnPadReplay *replay, const SaturnMachine *machine,
                            const char *input_path, const char *output_path);
void saturn_pad_replay_poll(void *user, uint64_t index, unsigned ports, SaturnDigitalPad pads[2]);
bool saturn_pad_replay_close(SaturnPadReplay *replay);

#endif
