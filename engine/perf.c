#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "perf.h"

#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

uint64_t saturn_perf_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (uint64_t)counter.QuadPart;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
#endif
}

uint64_t saturn_perf_frequency(void)
{
#ifdef _WIN32
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return (uint64_t)frequency.QuadPart;
#else
    return 1000000000;
#endif
}

void saturn_profile_reset(SaturnProfiler *profile)
{
    memset(profile, 0, sizeof(*profile));
    profile->random = 0x15fc6665;
    profile->next_sample = 1;
#if SATURNLLR_DEBUG_RINGS
    /* Calibrate a burst, since on Windows a single QPC pair can be below one
       tick. Take the cheapest batch to exclude scheduler pauses. */
    enum { READS = 4096 };
    uint64_t best = UINT64_MAX;
    for (unsigned pass = 0; pass < 5; ++pass) {
        const uint64_t start = saturn_perf_now();
        uint64_t end = start;
        for (unsigned i = 0; i < READS; ++i)
            end = saturn_perf_now();
        if (end - start < best)
            best = end - start;
    }
    profile->boundary_ticks = (double)best / READS;
#endif
}

void saturn_profile_begin_sample(SaturnProfiler *profile)
{
#if SATURNLLR_DEBUG_RINGS
    /* Vary the spacing to avoid sampling the same phase of a tight poll. */
    uint32_t random = profile->random;
    random ^= random << 13;
    random ^= random >> 17;
    random ^= random << 5;
    profile->random = random;
    profile->next_sample = 129 + (random & 255);
    ++profile->live.sampled_turns;
    profile->sampled = true;
    profile->bucket = SATURN_PERF_SCHEDULER;
    profile->since = saturn_perf_now();
#else
    profile->next_sample = UINT32_MAX;
#endif
}

void saturn_profile_finish_field(SaturnProfiler *profile, uint64_t field)
{
    profile->live.field = field;
    profile->live.begin_tick = profile->field_start;
    profile->live.end_tick = saturn_perf_now();
    profile->live.simulation_ticks = profile->live.end_tick - profile->field_start;
    profile->live.wall_ticks = profile->live.simulation_ticks;
#if SATURNLLR_DEBUG_RINGS
    profile->history[field % SATURN_PERF_HISTORY] = profile->live;
#endif
    profile->latest_field = field;
    profile->live = (SaturnPerfFrame){0};
    profile->field_start = 0;
}

bool saturn_perf_bucket_sampled(SaturnPerfBucket bucket)
{
    return bucket < SATURN_PERF_VDP1_DRAW;
}

const char *saturn_perf_bucket_name(SaturnPerfBucket bucket)
{
    static const char *const names[SATURN_PERF_BUCKETS] = {
        "scheduler", "master_code", "slave_code", "dispatch", "execution_map", "bus_smpc", "bus_cd", "bus_scsp",
        "bus_vdp1", "bus_vdp2", "bus_scu", "bus_sh2", "board_other", "smpc", "cd", "vdp2_timing",
        "scu_timers", "scu_dma", "scu_dsp", "sound_cpu", "vdp1_draw", "scsp_voices", "scsp_dsp",
        "host_file_read", "vdp2_compose", "upload", "present", "pacing", "audio_delivery"
    };
    return bucket < SATURN_PERF_BUCKETS ? names[bucket] : NULL;
}
