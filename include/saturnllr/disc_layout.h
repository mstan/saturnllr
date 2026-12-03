#ifndef SATURNLLR_DISC_LAYOUT_H
#define SATURNLLR_DISC_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum { SATURN_CD_MAX_TRACKS = 99, SATURN_CD_FAD_OFFSET = 150, SATURN_CD_RAW_BYTES = 2352 };
enum { SATURN_DISC_DIRECTORY_WINDOW = 256, SATURN_DISC_DIRECTORY = 2 };

typedef struct {
    unsigned track_count;
    uint32_t start_fad[SATURN_CD_MAX_TRACKS], leadout_fad;
    bool data_track[SATURN_CD_MAX_TRACKS];
} SaturnDiscLayout;

typedef struct {
    uint32_t fad, size;
    uint8_t unit, gap, number, attributes;
} SaturnDiscFileInfo;

/* A read delivers one full raw sector to the caller's buffer. */
typedef bool (*SaturnDiscRead)(void *user, uint32_t fad, uint8_t sector[SATURN_CD_RAW_BYTES]);
/* Returned bytes are immutable and valid until the mounted source is closed. */
typedef const uint8_t *(*SaturnDiscView)(void *user, uint32_t fad);
/* Entries 0 and 1 are the directory and its parent. Count omits those two entries. */
typedef bool (*SaturnDiscReadDirectory)(void *user, const SaturnDiscFileInfo *directory,
                                        unsigned first, SaturnDiscFileInfo *entries,
                                        unsigned *count, bool *more);
typedef void (*SaturnCdCommandSink)(void *user, uint64_t clocks, const uint16_t command[4],
                                    const uint16_t response[4], uint16_t interrupt);

typedef struct {
    SaturnDiscLayout layout;
    SaturnDiscRead read_sector;
    SaturnDiscReadDirectory read_directory;
    void *user;
    SaturnDiscView view_sector;
} SaturnDiscSource;

typedef struct SaturnCue SaturnCue;

#ifdef __cplusplus
extern "C" {
#endif

bool saturn_disc_cue_layout(const char *path, SaturnDiscLayout *layout);
SaturnCue *saturn_cue_open(const char *path);
const SaturnDiscSource *saturn_cue_source(const SaturnCue *cue);
/* Loaded raw-sector image, address = LBA * 2352 + byte. These operations
   never open the original files for writing. The owning runtime serializes
   writes with guest execution; use the shared mod transaction for guards. */
bool saturn_cue_image_read(SaturnCue *cue, uint64_t address, uint8_t *bytes, size_t size);
bool saturn_cue_image_write(SaturnCue *cue, uint64_t address, const uint8_t *bytes, size_t size);
void saturn_cue_close(SaturnCue *cue);

#ifdef __cplusplus
}
#endif
#endif
