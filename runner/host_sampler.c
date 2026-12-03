#include "host_sampler.h"
#include "saturnllr/perf.h"

#include <inttypes.h>
#include <stdlib.h>

#if SATURNLLR_DEBUG_RINGS && defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

enum { HOST_HISTORY = 1 << 18, HOST_HISTOGRAM = 1 << 16, SAMPLE_MS = 2 };
typedef struct { uint64_t tick; uintptr_t pc; } HostSample;
typedef struct { uintptr_t pc; uint64_t samples; } HostLeaf;

struct SaturnHostSampler {
    HANDLE thread, target, stop, timer;
    SRWLOCK lock;
    uint64_t written, unindexed, failed;
    uint64_t period_ticks, longest_probe, probes_over_period;
    unsigned indexed;
    HostSample samples[HOST_HISTORY];
    HostLeaf leaves[HOST_HISTOGRAM];
};

static void push(SaturnHostSampler *sampler, uint64_t tick, uintptr_t pc, uint64_t probe_ticks)
{
    AcquireSRWLockExclusive(&sampler->lock);
    if (probe_ticks > sampler->longest_probe)
        sampler->longest_probe = probe_ticks;
    sampler->probes_over_period += probe_ticks > sampler->period_ticks;
    sampler->samples[sampler->written++ & (HOST_HISTORY - 1)] = (HostSample){tick, pc};
    uint64_t hash = pc ^ (pc >> 31);
    hash *= UINT64_C(0x9e3779b97f4a7c15);
    unsigned slot = (unsigned)(hash >> 48);
    while (sampler->leaves[slot].pc && sampler->leaves[slot].pc != pc)
        slot = (slot + 1) & (HOST_HISTOGRAM - 1);
    if (sampler->leaves[slot].pc || sampler->indexed < HOST_HISTOGRAM / 2) {
        sampler->indexed += sampler->leaves[slot].pc == 0;
        sampler->leaves[slot].pc = pc;
        ++sampler->leaves[slot].samples;
    } else {
        ++sampler->unindexed;
    }
    ReleaseSRWLockExclusive(&sampler->lock);
}

static DWORD WINAPI sample_thread(void *user)
{
    SaturnHostSampler *sampler = user;
    const HANDLE events[] = {sampler->stop, sampler->timer};
    for (;;) {
        const DWORD event = sampler->timer ? WaitForMultipleObjects(2, events, FALSE, INFINITE) :
                                            WaitForSingleObject(sampler->stop, SAMPLE_MS);
        if (event == WAIT_OBJECT_0 || event == WAIT_FAILED)
            return 0;
        CONTEXT state = {0};
        state.ContextFlags = CONTEXT_CONTROL;
        const uint64_t tick = saturn_perf_now();
        const DWORD previous = SuspendThread(sampler->target);
        if (previous == (DWORD)-1)
            return 0;
        const bool sampled = previous == 0 && GetThreadContext(sampler->target, &state) && state.Rip;
        ResumeThread(sampler->target);
        if (sampled) {
            push(sampler, tick, (uintptr_t)state.Rip, saturn_perf_now() - tick);
        } else {
            AcquireSRWLockExclusive(&sampler->lock);
            ++sampler->failed;
            ReleaseSRWLockExclusive(&sampler->lock);
        }
    }
}

void saturn_host_sampler_stop(SaturnHostSampler *sampler)
{
    if (sampler && sampler->thread) {
        SetEvent(sampler->stop);
        WaitForSingleObject(sampler->thread, INFINITE);
        CloseHandle(sampler->thread);
        sampler->thread = NULL;
    }
}

void saturn_host_sampler_destroy(SaturnHostSampler *sampler)
{
    if (sampler) {
        saturn_host_sampler_stop(sampler);
        if (sampler->timer)
            CloseHandle(sampler->timer);
        if (sampler->stop)
            CloseHandle(sampler->stop);
        if (sampler->target)
            CloseHandle(sampler->target);
        free(sampler);
    }
}

SaturnHostSampler *saturn_host_sampler_start(void)
{
    SaturnHostSampler *sampler = calloc(1, sizeof(*sampler));
    if (!sampler)
        return NULL;
    sampler->period_ticks = saturn_perf_frequency() * SAMPLE_MS / 1000;
    InitializeSRWLock(&sampler->lock);
    sampler->target = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                 FALSE, GetCurrentThreadId());
    sampler->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!sampler->target || !sampler->stop) {
        saturn_host_sampler_destroy(sampler);
        return NULL;
    }
    sampler->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (sampler->timer) {
        const LARGE_INTEGER delay = {.QuadPart = -10000 * SAMPLE_MS};
        if (!SetWaitableTimer(sampler->timer, &delay, SAMPLE_MS, NULL, NULL, FALSE)) {
            CloseHandle(sampler->timer);
            sampler->timer = NULL;
        }
    }
    sampler->thread = CreateThread(NULL, 0, sample_thread, sampler, 0, NULL);
    if (!sampler->thread) {
        saturn_host_sampler_destroy(sampler);
        return NULL;
    }
    return sampler;
}

bool saturn_host_sampler_report(FILE *out, SaturnHostSampler *sampler, uint64_t begin, uint64_t end)
{
    if (!sampler)
        return fputs("{\"mode\":\"unavailable\"}", out) >= 0;

    AcquireSRWLockShared(&sampler->lock);
    const uint64_t oldest = sampler->written > HOST_HISTORY ? sampler->written - HOST_HISTORY : 0;
    fprintf(out, "{\"mode\":\"windows_x64_leaf\",\"nominal_period_ms\":%d,\"high_resolution_timer\":%s,"
                 "\"image_base\":\"%" PRIxPTR "\",\"overwritten\":%" PRIu64 ",\"failed\":%" PRIu64
                 ",\"histogram_dropped\":%" PRIu64 ",\"longest_probe_ticks\":%" PRIu64
                 ",\"probes_over_period\":%" PRIu64 ",\"samples_tick_pc\":[",
            SAMPLE_MS, sampler->timer ? "true" : "false", (uintptr_t)GetModuleHandleW(NULL),
            oldest, sampler->failed, sampler->unindexed, sampler->longest_probe, sampler->probes_over_period);
    bool comma = false;
    for (uint64_t i = oldest; i < sampler->written; ++i) {
        const HostSample *sample = &sampler->samples[i & (HOST_HISTORY - 1)];
        if (sample->tick >= begin && sample->tick <= end) {
            fprintf(out, "%s[%" PRIu64 ",\"%" PRIxPTR "\"]", comma ? "," : "", sample->tick, sample->pc);
            comma = true;
        }
    }
    fputs("],\"whole_run_leaf_counts_pc_count\":[", out);
    comma = false;
    for (unsigned i = 0; i < HOST_HISTOGRAM; ++i) {
        const HostLeaf *leaf = &sampler->leaves[i];
        if (leaf->pc) {
            fprintf(out, "%s[\"%" PRIxPTR "\",%" PRIu64 "]", comma ? "," : "", leaf->pc, leaf->samples);
            comma = true;
        }
    }
    fputs("]}", out);
    ReleaseSRWLockShared(&sampler->lock);
    return !ferror(out);
}

#else
SaturnHostSampler *saturn_host_sampler_start(void) { return NULL; }
void saturn_host_sampler_stop(SaturnHostSampler *sampler) { (void)sampler; }
void saturn_host_sampler_destroy(SaturnHostSampler *sampler) { (void)sampler; }

bool saturn_host_sampler_report(FILE *out, SaturnHostSampler *sampler, uint64_t begin, uint64_t end)
{
    (void)sampler;
    (void)begin;
    (void)end;
    return fputs("{\"mode\":\"unavailable\"}", out) >= 0;
}
#endif
