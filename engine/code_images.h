#ifndef SATURNLLR_CODE_IMAGES_H
#define SATURNLLR_CODE_IMAGES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Preparation records every distinct program that runs in a declared work-RAM window.
   An image is identified by the words it executed: while they all stand in memory it is
   the same program, whatever happens to its data. Writes are watched on those words only,
   so nothing here depends on when, how often or by which device a window is loaded. */
enum {
    SATURN_CODE_WINDOWS = 32, SATURN_CODE_IMAGES = 256,
    /* A program that changes at most this many of its executed words, and at most one in
       sixteen, patches itself. More is another program. */
    SATURN_CODE_PATCHED_WORDS = 16
};

typedef struct {
    uint32_t source, target;
    uint16_t word;
    uint8_t kind;
} SaturnExecutionTarget;

typedef struct {
    uint16_t value, last;  /* The value held longest so far, and the one last seen. */
    uint16_t longest, run; /* For how many samples. */
} SaturnCodeWord;

typedef struct {
    unsigned window;
    uint64_t first_field, last_field;
    unsigned samples;
    size_t executed_words, patched_words;
    uint8_t *executed, *patched; /* One bit per window word. */
    SaturnCodeWord *words;
    SaturnExecutionTarget *targets;
    size_t target_count, target_slots;
} SaturnCodeImage;

typedef struct {
    uint32_t base, size;
    unsigned bank;
    SaturnCodeImage *current;
    bool changed, active; /* An executed word was written; the window ran in this field. */
} SaturnCodeWindow;

typedef struct {
    const uint8_t *ram[2];
    SaturnCodeWindow windows[SATURN_CODE_WINDOWS];
    unsigned window_count, image_count;
    SaturnCodeImage *images[SATURN_CODE_IMAGES]; /* In order of first execution. */
    uint32_t pages[2][256];                      /* The windows on each 4 KiB page. */
    uint8_t guard[2][1024 * 1024 / 16];          /* Executed words of the current images. */
    uint64_t field, stale_fetches;
    bool failed; /* Out of images or memory: the record is incomplete. */
} SaturnCodeImages;

void saturn_code_images_free(SaturnCodeImages *images);
bool saturn_code_images_window(SaturnCodeImages *images, uint32_t base, size_t size,
                               const uint8_t *low_ram, const uint8_t *high_ram);
void saturn_code_images_execute(SaturnCodeImages *images, unsigned bank, uint32_t offset, uint16_t word);
void saturn_code_images_transfer(SaturnCodeImages *images, SaturnExecutionTarget edge, bool executed_source);
void saturn_code_images_changed(SaturnCodeImages *images, unsigned bank, uint32_t offset);
/* Sample the windows that ran in the field that just ended. */
void saturn_code_images_field(SaturnCodeImages *images, uint64_t field);
/* The image's bytes, big-endian, and its own execution evidence. */
bool saturn_code_image_write(const SaturnCodeImages *images, unsigned index, FILE *bytes, FILE *map);

/* Before a store of size bytes, most significant first in value. */
static inline void saturn_code_images_store(SaturnCodeImages *images, unsigned bank, uint32_t offset,
                                            unsigned size, uint32_t value)
{
    if (!images->window_count)
        return;
    for (unsigned i = 0; i < size; ++i) {
        const uint32_t at = offset + i;
        if ((images->guard[bank][at >> 4] >> ((at >> 1) & 7) & 1) &&
            images->ram[bank][at] != (uint8_t)(value >> (8 * (size - i - 1))))
            saturn_code_images_changed(images, bank, at);
    }
}

#endif
