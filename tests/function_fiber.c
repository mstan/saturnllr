#include "function_fiber.h"

#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: " #test "\n", __LINE__); return 1; } } while (0)

enum { DEEP = 200 };

typedef struct {
    SaturnFunctionFiber *fiber;
    unsigned entered, deepest, wanted, left;
    double sum;
} Guest;

static void descend(Guest *guest, unsigned level, double value)
{
    volatile char stack[256];
    stack[level % sizeof(stack)] = (char)level;
    guest->sum += value * 0.5;
    if (level < guest->wanted) {
        descend(guest, level + 1, value + 1);
    } else {
        guest->deepest = level;
        saturn_function_fiber_yield(guest->fiber);
        saturn_function_fiber_yield(guest->fiber);
    }
    guest->left += (unsigned char)stack[level % sizeof(stack)] == (level & 255);
}

static void enter(void *user)
{
    Guest *guest = user;
    ++guest->entered;
    guest->left = 0;
    descend(guest, 0, guest->entered);
}

int main(void)
{
    bool attached;
    CHECK(saturn_function_scheduler_enter(&attached));
    Guest guest = {0};
    CHECK((guest.fiber = saturn_function_fiber_create(enter, &guest)));

    /* A restart before the first call, in the middle of calls of every depth, and after the end. */
    const bool can = saturn_function_fiber_restart(guest.fiber);
    unsigned entered = 0;
    for (unsigned i = 0; can && i < 20000; ++i) {
        guest.wanted = i % DEEP;
        CHECK(saturn_function_fiber_resume(guest.fiber) && guest.entered == ++entered && guest.deepest == i % DEEP && !guest.left);
        if (i % 3)
            CHECK(saturn_function_fiber_resume(guest.fiber) && guest.entered == entered && !guest.left);
        if (i % 3 == 2) {
            CHECK(saturn_function_fiber_resume(guest.fiber) && guest.left == guest.wanted + 1);
            CHECK(!saturn_function_fiber_resume(guest.fiber));
        }
        CHECK(saturn_function_fiber_restart(guest.fiber));
    }
    saturn_function_fiber_destroy(guest.fiber);

    /* Without one, a fiber runs to its end once. */
    guest = (Guest){.wanted = 5};
    CHECK((guest.fiber = saturn_function_fiber_create(enter, &guest)));
    for (unsigned i = 0; i < 3; ++i)
        CHECK(saturn_function_fiber_resume(guest.fiber) && guest.entered == 1 && guest.left == (i < 2 ? 0 : 6));
    CHECK(!saturn_function_fiber_resume(guest.fiber));
    saturn_function_fiber_destroy(guest.fiber);
    saturn_function_scheduler_leave(attached);
    return 0;
}
