#ifndef SATURNLLR_SMPC_H
#define SATURNLLR_SMPC_H

#include "saturnllr/machine.h"

enum { SATURN_SMPC_NORTH_AMERICA_REGION = 4, SATURN_SMPC_NORTH_AMERICA_AREA = 'U' };

typedef struct {
    uint64_t completion_clock;
    uint64_t rtc_clock;
    uint64_t pad_polls;
    SaturnPadPoll pad_poll;
    void *pad_user;
    unsigned pending_clocks;
    unsigned clock_hz;
    uint8_t command, pending_command, status, port_modes;
    uint8_t input[7], output[32];
    uint8_t rtc[7], memory[4], setting[7], pending_input[7];
    bool rtc_set, slave_on, clock_reset_pending, clock_wakeup;
    bool busy, reset_disabled, want_peripherals, peripheral_packet, awaiting_continue;
} SaturnSmpc;

typedef enum {
    SATURN_SMPC_NONE, SATURN_SMPC_INTERRUPT, SATURN_SMPC_SOUND_START, SATURN_SMPC_SOUND_STOP,
    SATURN_SMPC_SLAVE_START, SATURN_SMPC_SLAVE_STOP,
    SATURN_SMPC_CLOCK_320, SATURN_SMPC_CLOCK_352, SATURN_SMPC_NMI
} SaturnSmpcEvent;

void saturn_smpc_power_on(SaturnSmpc *smpc);
bool saturn_smpc_load_battery(SaturnSmpc *smpc, const uint8_t rtc[7], bool rtc_set, const uint8_t memory[4]);
bool saturn_smpc_get_battery(SaturnSmpc *smpc, uint64_t clocks, uint8_t rtc[7], uint8_t memory[4]);
bool saturn_smpc_read(const SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t *value);
bool saturn_smpc_write(SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks);
SaturnSmpcEvent saturn_smpc_advance(SaturnSmpc *smpc, const SaturnDigitalPad pads[2],
                                   bool sound_running, uint64_t clocks);
void saturn_smpc_vblank_in(SaturnSmpc *smpc, uint64_t clocks);
uint64_t saturn_smpc_event_deadline(const SaturnSmpc *smpc);

#endif
