#ifndef SATURNLLR_CD_BLOCK_H
#define SATURNLLR_CD_BLOCK_H

#include "saturnllr/disc_layout.h"

typedef struct {
    const SaturnDiscSource *source;
    uint16_t command[4], response[4], interrupt, mask;
    uint64_t command_deadline;
    unsigned toc_word;
    bool toc_active, initialized;
} SaturnCdBlock;

void saturn_cd_reset(SaturnCdBlock *cd, const SaturnDiscSource *source);
bool saturn_cd_read(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t *value);
bool saturn_cd_write(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t value,
                     uint64_t clocks);
void saturn_cd_advance(SaturnCdBlock *cd, uint64_t clocks);

#endif
