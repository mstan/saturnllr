#ifndef SATURNLLR_DISC_LAYOUT_H
#define SATURNLLR_DISC_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

enum { SATURN_CD_MAX_TRACKS = 99, SATURN_CD_FAD_OFFSET = 150, SATURN_CD_RAW_BYTES = 2352 };

typedef struct {
    unsigned track_count;
    uint32_t start_fad[SATURN_CD_MAX_TRACKS], leadout_fad;
    bool data_track[SATURN_CD_MAX_TRACKS];
} SaturnDiscLayout;

/* A read delivers one full raw sector to the caller's buffer. */
typedef bool (*SaturnDiscRead)(void *user, uint32_t fad, uint8_t sector[SATURN_CD_RAW_BYTES]);

typedef struct {
    SaturnDiscLayout layout;
    SaturnDiscRead read_sector;
    void *user;
} SaturnDiscSource;

typedef struct SaturnCue SaturnCue;

#ifdef __cplusplus
extern "C" {
#endif

bool saturn_disc_cue_layout(const char *path, SaturnDiscLayout *layout);
SaturnCue *saturn_cue_open(const char *path);
const SaturnDiscSource *saturn_cue_source(const SaturnCue *cue);
void saturn_cue_close(SaturnCue *cue);

#ifdef __cplusplus
}
#endif
#endif
