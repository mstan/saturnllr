#ifndef SATURNLLR_CODE_WRITES_H
#define SATURNLLR_CODE_WRITES_H

#include "saturnllr/machine.h"

/* Every distinct store to a code word: which word, what it held, what it got, and who wrote
   it. Stores of the value already there are kept too, since the same writer can store another
   value elsewhere; a loader writes many of those, so each writer keeps this many words. */
enum {
    SATURN_CODE_WRITE_ROWS = 2048, SATURN_CODE_WRITE_SLOTS = 2 * SATURN_CODE_WRITE_ROWS,
    SATURN_CODE_QUIET_WORDS = 32, SATURN_CODE_QUIET_WRITERS = 256
};

typedef struct {
    SaturnCodeWrite rows[SATURN_CODE_WRITE_ROWS]; /* In order of their first store. */
    uint16_t slots[SATURN_CODE_WRITE_SLOTS];      /* Row number plus one. */
    struct { uint32_t pc; uint8_t writer, pc_state, words; } quiet[SATURN_CODE_QUIET_WRITERS];
    size_t count;
    uint64_t lost, quiet_lost; /* Stores without a row, by whether they changed the word. */
} SaturnCodeWrites;

/* Count store.hits more stores of this row. */
void saturn_code_writes_add(SaturnCodeWrites *writes, const SaturnCodeWrite *store);

#endif
