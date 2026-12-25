#ifndef SATURNLLR_WIDE_SITES_H
#define SATURNLLR_WIDE_SITES_H

#include "sh2_recomp/function.h"

#include <stdbool.h>
#include <stdint.h>

/* Instructions of a title that know how wide the screen is. title.json lists them under widescreen.sites with the
 * instruction word expected there, and tools/title_widescreen.py builds each program's table. Without a margin
 * every one of them does what the original does. Compiled code asks at its own sites, and the engine's
 * instruction step finds them by address. A right side moves out by the margin and a left side by its negative. */
typedef enum {
    SATURN_WIDE_LIMIT_RM = 1, /* A comparison (CMP/GE or CMP/GT) with the limit in Rm, or CMP/PZ with its zero. */
    SATURN_WIDE_LIMIT_RN,     /* A comparison with the limit in Rn. */
    SATURN_WIDE_SLOPE,        /* A loaded constant: the half width over the depth. Grows with the picture, by key_offset
                               * percent more where a part of the value stands for something else. */
    SATURN_WIDE_RADIUS,       /* A loaded constant: how far a sphere reaches over a side with that slope. */
    SATURN_WIDE_POSITION,     /* The result is a position. Moves with its side. */
    SATURN_WIDE_ANCHOR,       /* The result is a 2D object's position. Moves with the side its key is anchored to. */
    SATURN_WIDE_SIGNED,       /* The result is a position's high word, which the original knows to be positive. Now it has a sign. */
    SATURN_WIDE_REACH,        /* The result is how far off, or minus that, the game wakes what comes near. Grows with the
                               * picture and key_offset percent more, up to units. The same in every scene, because a game
                               * lists what is near while it still loads. */
    SATURN_WIDE_CALL,         /* The title's own function gets the result and gives the one to go on with. units is its index.
                               * It runs in every scene and at any width. */
    SATURN_WIDE_ROOM          /* The result is the free entries left in a list of the game's, or the address of the next
                               * one below units, in entries of key_offset bytes. Only observed, at any width. */
} SaturnWideKind;

typedef struct SaturnWideSite {
    uint32_t pc;
    uint16_t word;
    uint8_t kind;
    int8_t side;   /* -1 left, +1 right. */
    int32_t units; /* To one dot, or a slope or radius constant's half width over depth in 1/65536, or a reach's limit. */
    uint8_t key_register; /* SATURN_WIDE_ANCHOR: the object, and where in it the long word is that names its kind. */
    uint8_t key_offset; /* Percent for a slope or a reach, bytes in a list's entry for a room. */
    uint8_t live;  /* The game patches this instruction while it runs, so it is compared every time. */
    uint8_t state; /* Set by the engine: 0 not reached, 1 as expected, 2 other code there. */
} SaturnWideSite;

#ifdef __cplusplus
extern "C" {
#endif
/* rn and rm are the compared values, CMP/PZ's only one in rm. object is the value of the key register. */
bool saturn_wide_test(const Sh2FunctionContext *context, SaturnWideSite *site, uint32_t rn, uint32_t rm, bool original);
uint32_t saturn_wide_value(const Sh2FunctionContext *context, SaturnWideSite *site, uint32_t object, uint32_t original);
#ifdef __cplusplus
}
#endif

#endif
