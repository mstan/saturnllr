#ifndef SATURNLLR_DISC_LAYOUT_H
#define SATURNLLR_DISC_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

enum { SATURN_CD_MAX_TRACKS = 99, SATURN_CD_FAD_OFFSET = 150 };

typedef struct {
    unsigned track_count;
    uint32_t start_fad[SATURN_CD_MAX_TRACKS], leadout_fad;
    bool data_track[SATURN_CD_MAX_TRACKS];
} SaturnDiscLayout;

#ifdef __cplusplus
extern "C" {
#endif

bool saturn_disc_cue_layout(const char *path, SaturnDiscLayout *layout);

#ifdef __cplusplus
}
#endif
#endif
