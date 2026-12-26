#include "motion_pace.h"

enum { SAMPLE = 32 }; /* Pictures before output comes closer to a game that draws more often again. */

void saturn_motion_reset(SaturnMotionPace *pace)
{
    *pace = (SaturnMotionPace){.field = pace->field, .span = 1, .steady = 1};
}

int saturn_motion_next(SaturnMotionPace *pace, bool moved, bool touched)
{
    const uint64_t now = ++pace->field;
    if (!pace->span)
        saturn_motion_reset(pace);
    const uint64_t last = pace->pictures ? pace->fields[(pace->pictures - 1) % SATURN_MOTION_PICTURES] : 0;
    const uint64_t gap = now - last;
    const bool calm = now - pace->moved > 2 * SATURN_MOTION_LONGEST;
    if (moved)
        pace->moved = now;
    if (pace->pictures && !moved && !(touched && (calm || gap >= SATURN_MOTION_LONGEST))) {
        /* Nothing new when it was due. Either the game draws less often, or its picture stands still. */
        if (gap >= SATURN_MOTION_LONGEST)
            pace->span = pace->steady;
        else if (gap >= pace->span)
            ++pace->span;
        return -1;
    }
    if (gap <= SATURN_MOTION_LONGEST) {
        pace->steady = pace->span;
        if (gap > pace->widest)
            pace->widest = (unsigned)gap;
        if (++pace->arrivals == SAMPLE) {
            pace->span = pace->steady = pace->widest;
            pace->widest = pace->arrivals = 0;
        }
    }
    const unsigned place = (unsigned)(pace->pictures++ % SATURN_MOTION_PICTURES);
    pace->fields[place] = now;
    return (int)place;
}

SaturnMotionSpan saturn_motion_span(const SaturnMotionPace *pace)
{
    const uint64_t kept = pace->pictures < SATURN_MOTION_PICTURES ? pace->pictures : SATURN_MOTION_PICTURES;
    const uint64_t start = pace->field > pace->span ? pace->field - pace->span : 0;
    uint64_t to = pace->pictures - 1;
    /* The first picture after the start, and the one before it. */
    while (to > pace->pictures - kept && pace->fields[(to - 1) % SATURN_MOTION_PICTURES] > start)
        --to;
    const uint64_t end = pace->fields[to % SATURN_MOTION_PICTURES];
    const unsigned place = (unsigned)(to % SATURN_MOTION_PICTURES);
    if (end <= start || to == pace->pictures - kept)
        return (SaturnMotionSpan){place, place, to, 1, 0};
    uint64_t begin = pace->fields[(to - 1) % SATURN_MOTION_PICTURES];
    if (end - begin > SATURN_MOTION_LONGEST)
        begin = end - pace->span; /* It stood still until then. */
    const double length = 1.0 / (double)(end - begin);
    return (SaturnMotionSpan){(unsigned)((to - 1) % SATURN_MOTION_PICTURES), place, to,
                              start > begin ? (double)(start - begin) * length : 0, length};
}
