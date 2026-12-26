#ifndef SATURNLLR_FUNCTION_FIBER_H
#define SATURNLLR_FUNCTION_FIBER_H

#include <stdbool.h>

typedef struct SaturnFunctionFiber SaturnFunctionFiber;

bool saturn_function_scheduler_enter(bool *attached);
void saturn_function_scheduler_leave(bool attached);
SaturnFunctionFiber *saturn_function_fiber_create(void (*entry)(void *), void *user);
/* The scheduler owns resume/destroy. The guest owns yield and may nest
   calls arbitrarily until it returns or reaches a cooperative safepoint. */
bool saturn_function_fiber_resume(SaturnFunctionFiber *fiber);
void saturn_function_fiber_yield(SaturnFunctionFiber *fiber);
/* Drops whatever the guest was doing, so that the next resume calls its entry anew: a new stack costs much more. False
 * where the platform cannot, and then the fiber is only good for destroy. */
bool saturn_function_fiber_restart(SaturnFunctionFiber *fiber);
void saturn_function_fiber_destroy(SaturnFunctionFiber *fiber);

#endif
