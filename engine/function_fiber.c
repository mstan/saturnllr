#include "function_fiber.h"

#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* The jump stays on one stack and passes only generated code and the engine's own C, which hold nothing to release. The
 * compiler's own jump does not unwind either, and so takes no notice of how deep the guest was. */
#ifdef __GNUC__
typedef void *FiberStart[5];
#define MARK_START(start) __builtin_setjmp(start)
#define JUMP_TO(start) __builtin_longjmp(start, 1)
#else
#include <setjmp.h>
typedef jmp_buf FiberStart;
#define MARK_START(start) setjmp(start)
#define JUMP_TO(start) longjmp(start, 1)
#endif

struct SaturnFunctionFiber {
    void (*entry)(void *);
    void *user, *native, *scheduler;
    FiberStart start;
    bool started, finished, restart;
};

bool saturn_function_scheduler_enter(bool *attached)
{
    *attached = !IsThreadAFiber();
    return !*attached || ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
}

void saturn_function_scheduler_leave(bool attached)
{
    if (attached)
        ConvertFiberToThread();
}

static VOID WINAPI run_fiber(void *user)
{
    SaturnFunctionFiber *const volatile fiber = user;
    fiber->started = true;
    for (;;) {
        (void)MARK_START(fiber->start);
        fiber->restart = false;
        fiber->entry(fiber->user);
        fiber->finished = true;
        SwitchToFiber(fiber->scheduler); /* Only a restart comes back. */
    }
}

SaturnFunctionFiber *saturn_function_fiber_create(void (*entry)(void *), void *user)
{
    SaturnFunctionFiber *fiber = calloc(1, sizeof(*fiber));
    if (!fiber)
        return NULL;
    fiber->entry = entry;
    fiber->user = user;
    fiber->native = CreateFiberEx(64 * 1024, 8 * 1024 * 1024, FIBER_FLAG_FLOAT_SWITCH, run_fiber, fiber);
    if (!fiber->native) {
        free(fiber);
        return NULL;
    }
    return fiber;
}

bool saturn_function_fiber_resume(SaturnFunctionFiber *fiber)
{
    if (fiber->finished || !IsThreadAFiber())
        return false;
    fiber->scheduler = GetCurrentFiber();
    SwitchToFiber(fiber->native);
    return true;
}

void saturn_function_fiber_yield(SaturnFunctionFiber *fiber)
{
    SwitchToFiber(fiber->scheduler);
    if (fiber->restart)
        JUMP_TO(fiber->start);
}

bool saturn_function_fiber_restart(SaturnFunctionFiber *fiber)
{
    fiber->restart = fiber->started && !fiber->finished;
    fiber->finished = false;
    return true;
}

void saturn_function_fiber_destroy(SaturnFunctionFiber *fiber)
{
    if (fiber) {
        DeleteFiber(fiber->native);
        free(fiber);
    }
}

#else
#include <pthread.h>

struct SaturnFunctionFiber {
    void (*entry)(void *);
    void *user;
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    pthread_t native;
    bool running, stopping, finished;
};

bool saturn_function_scheduler_enter(bool *attached)
{
    *attached = false;
    return true;
}

void saturn_function_scheduler_leave(bool attached)
{
    (void)attached;
}

static bool wait_for_baton(SaturnFunctionFiber *fiber)
{
    while (!fiber->running && !fiber->stopping)
        pthread_cond_wait(&fiber->ready, &fiber->mutex);
    return !fiber->stopping;
}

static void *run_fiber(void *user)
{
    SaturnFunctionFiber *fiber = user;
    pthread_mutex_lock(&fiber->mutex);
    const bool start = wait_for_baton(fiber);
    pthread_mutex_unlock(&fiber->mutex);
    if (start)
        fiber->entry(fiber->user);
    pthread_mutex_lock(&fiber->mutex);
    fiber->running = false;
    fiber->finished = true;
    pthread_cond_signal(&fiber->ready);
    pthread_mutex_unlock(&fiber->mutex);
    return NULL;
}

SaturnFunctionFiber *saturn_function_fiber_create(void (*entry)(void *), void *user)
{
    SaturnFunctionFiber *fiber = calloc(1, sizeof(*fiber));
    if (!fiber)
        return NULL;
    fiber->entry = entry;
    fiber->user = user;
    if (!pthread_mutex_init(&fiber->mutex, NULL)) {
        if (!pthread_cond_init(&fiber->ready, NULL)) {
            if (!pthread_create(&fiber->native, NULL, run_fiber, fiber))
                return fiber;
            pthread_cond_destroy(&fiber->ready);
        }
        pthread_mutex_destroy(&fiber->mutex);
    }
    free(fiber);
    return NULL;
}

bool saturn_function_fiber_resume(SaturnFunctionFiber *fiber)
{
    pthread_mutex_lock(&fiber->mutex);
    const bool resumed = !fiber->finished;
    if (resumed) {
        fiber->running = true;
        pthread_cond_signal(&fiber->ready);
        while (fiber->running)
            pthread_cond_wait(&fiber->ready, &fiber->mutex);
    }
    pthread_mutex_unlock(&fiber->mutex);
    return resumed;
}

void saturn_function_fiber_yield(SaturnFunctionFiber *fiber)
{
    pthread_mutex_lock(&fiber->mutex);
    fiber->running = false;
    pthread_cond_signal(&fiber->ready);
    const bool resume = wait_for_baton(fiber);
    pthread_mutex_unlock(&fiber->mutex);
    if (!resume)
        pthread_exit(NULL);
}

bool saturn_function_fiber_restart(SaturnFunctionFiber *fiber)
{
    (void)fiber;
    return false;
}

void saturn_function_fiber_destroy(SaturnFunctionFiber *fiber)
{
    if (fiber) {
        pthread_mutex_lock(&fiber->mutex);
        fiber->stopping = true;
        pthread_cond_signal(&fiber->ready);
        pthread_mutex_unlock(&fiber->mutex);
        pthread_join(fiber->native, NULL);
        pthread_cond_destroy(&fiber->ready);
        pthread_mutex_destroy(&fiber->mutex);
        free(fiber);
    }
}
#endif
