#ifndef SATURNLLR_NATIVE_MISSES_H
#define SATURNLLR_NATIVE_MISSES_H

#include "saturnllr/machine.h"

/* Every distinct arrival at code without a bound module, for a whole session. The table grows
   as a title shows new ones, up to more rows than its code has functions. */
enum { SATURN_NATIVE_MISS_FIRST_ROWS = 256, SATURN_NATIVE_MISS_ROWS = 65536 };

typedef struct {
    SaturnNativeMiss *rows; /* In order of their first arrival. */
    uint32_t *slots;        /* Row number plus one, twice as many as there is room for rows. */
    size_t count, room;
    uint64_t lost; /* Arrivals without a row. */
} SaturnNativeMisses;

/* Count one more arrival of this row and return its number, or SIZE_MAX without room. Its first
   words are read from code, which can be NULL, when the row is new. */
size_t saturn_native_misses_add(SaturnNativeMisses *misses, const SaturnNativeMiss *arrival, const uint8_t *code);
void saturn_native_misses_clear(SaturnNativeMisses *misses);
void saturn_native_misses_free(SaturnNativeMisses *misses);

#endif
