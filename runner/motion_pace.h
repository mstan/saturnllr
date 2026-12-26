#ifndef SATURNLLR_RUNNER_MOTION_PACE_H
#define SATURNLLR_RUNNER_MOTION_PACE_H

#include <stdbool.h>
#include <stdint.h>

/* When to show what lies between the pictures of a game, which may draw a new one in every field or only in every second, third or
 * fourth. Output runs behind the game by as many fields as a picture lasts, so that its motion is spread evenly over them. */
enum { SATURN_MOTION_LONGEST = 4, SATURN_MOTION_PICTURES = SATURN_MOTION_LONGEST + 1 };

typedef struct {
    uint64_t field, fields[SATURN_MOTION_PICTURES]; /* Now, and when each of the last pictures came. */
    uint64_t moved;                                 /* When something last moved. */
    uint64_t pictures;                              /* So far. Number n is in place n % SATURN_MOTION_PICTURES. */
    unsigned span, steady, widest, arrivals;        /* Fields to a picture: now, before a still, and in the current sample. */
} SaturnMotionPace;

/* What one field shows. With one picture alone, from == to. */
typedef struct {
    unsigned from, to;    /* Places. */
    uint64_t pair;        /* Another number for another pair. */
    double begin, length; /* The way from one to the other, at the start of the field and within it. */
} SaturnMotionSpan;

void saturn_motion_reset(SaturnMotionPace *pace);
/* The next field. moved: something drawn or scrolled is new. touched: only colors or patterns are, which can wait for the
 * next picture. Returns the place for this field's picture, or -1 when it needs none. */
int saturn_motion_next(SaturnMotionPace *pace, bool moved, bool touched);
SaturnMotionSpan saturn_motion_span(const SaturnMotionPace *pace);

#endif
