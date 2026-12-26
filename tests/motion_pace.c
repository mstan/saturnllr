#include "motion_pace.h"

#include <math.h>
#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); return 1; } } while (0)

/* Where the output is in the game's motion at the start of a field: picture n shows the game at field when[n]. */
static double shown(const SaturnMotionPace *pace)
{
    const SaturnMotionSpan span = saturn_motion_span(pace);
    const double from = (double)pace->fields[span.from], to = (double)pace->fields[span.to];
    return from + (to - from) * span.begin;
}

/* A game that draws every so many fields moves on by exactly one field's worth in each. */
static int even(unsigned every)
{
    SaturnMotionPace pace = {0};
    double before = 0;
    for (unsigned field = 1; field <= 200; ++field) {
        saturn_motion_next(&pace, field % every == 0 || field == 1, false);
        const double now = shown(&pace);
        if (field > 20) {
            CHECK(pace.span == every);
            CHECK(fabs(now - before - 1) < 1e-9);
            CHECK(fabs(now - (double)(pace.field - every)) < 1e-9);
        }
        before = now;
    }
    return 0;
}

int main(void)
{
    for (unsigned every = 1; every <= SATURN_MOTION_LONGEST; ++every)
        if (even(every))
            return 1;

    /* A still does not count as slow, and the pace before it goes on after it. */
    SaturnMotionPace pace = {0};
    for (unsigned field = 1; field <= 100; ++field)
        saturn_motion_next(&pace, field % 2 == 0, false);
    CHECK(pace.span == 2);
    for (unsigned field = 0; field < 50; ++field)
        CHECK(saturn_motion_next(&pace, false, false) == -1);
    SaturnMotionSpan span = saturn_motion_span(&pace);
    CHECK(pace.span == 2 && span.from == span.to);
    CHECK(saturn_motion_next(&pace, true, false) >= 0);
    span = saturn_motion_span(&pace);
    CHECK(pace.span == 2 && span.from != span.to && span.begin == 0 && span.length == 0.5);
    CHECK(saturn_motion_next(&pace, false, false) == -1);
    span = saturn_motion_span(&pace);
    CHECK(pace.span == 2 && span.begin == 0.5 && span.length == 0.5);

    /* One slow picture makes the output wait, never go back. A game that is fast again gets the short delay back. */
    double before = shown(&pace);
    for (unsigned field = 0; field < 200; ++field) {
        saturn_motion_next(&pace, field != 0 && field != 1 && field % (field < 40 ? 2 : 1) == 0, false);
        const double now = shown(&pace);
        CHECK(now >= before);
        before = now;
    }
    CHECK(pace.span == 1);

    /* New colors alone wait for the picture they belong to, but not for ever. */
    pace = (SaturnMotionPace){0};
    for (unsigned field = 1; field <= 100; ++field)
        CHECK((saturn_motion_next(&pace, field % 2 == 0, true) >= 0) == (field % 2 == 0 || field == 1));
    CHECK(pace.span == 2);
    for (unsigned field = 1; field < SATURN_MOTION_LONGEST; ++field)
        CHECK(saturn_motion_next(&pace, false, true) == -1);
    CHECK(saturn_motion_next(&pace, false, true) >= 0);
    return 0;
}
