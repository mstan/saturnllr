#ifndef SATURNLLR_ENGINE_PERF_H
#define SATURNLLR_ENGINE_PERF_H

#include "saturnllr/perf.h"

typedef struct SaturnProfiler {
    SaturnPerfFrame live, history[SATURN_PERF_HISTORY];
    uint64_t field_start, since, latest_field;
    uint64_t last_native_instructions[2], last_interpreted_instructions[2], last_interrupts[2], last_sound_instructions, last_pad_polls;
    uint32_t next_sample, random;
    double boundary_ticks;
    SaturnPerfBucket bucket;
    bool sampled;
} SaturnProfiler;

void saturn_profile_reset(SaturnProfiler *profile);
void saturn_profile_begin_sample(SaturnProfiler *profile);
void saturn_profile_finish_field(SaturnProfiler *profile, uint64_t field);

static inline void saturn_profile_charge(SaturnProfiler *profile, uint64_t now)
{
    profile->live.ticks[profile->bucket] += now - profile->since;
    ++profile->live.sampled_boundaries[profile->bucket];
}

static inline void saturn_profile_bucket(SaturnProfiler *profile, SaturnPerfBucket bucket)
{
    if (profile->sampled && profile->bucket != bucket) {
        const uint64_t now = saturn_perf_now();
        saturn_profile_charge(profile, now);
        profile->since = now;
        profile->bucket = bucket;
    }
}

static inline void saturn_profile_end_sample(SaturnProfiler *profile)
{
    if (profile->sampled) {
        saturn_profile_charge(profile, saturn_perf_now());
        profile->sampled = false;
    }
}

/* Exact spans run on all turns and stop any sampled parent clock. */
static inline uint64_t saturn_profile_exact_begin(SaturnProfiler *profile)
{
    if (!SATURNLLR_DEBUG_RINGS || !profile)
        return 0;
    const uint64_t now = saturn_perf_now();
    if (profile->sampled)
        saturn_profile_charge(profile, now);
    return now;
}

static inline void saturn_profile_exact_end(SaturnProfiler *profile, SaturnPerfBucket bucket, uint64_t start)
{
    if (SATURNLLR_DEBUG_RINGS && profile) {
        const uint64_t now = saturn_perf_now();
        profile->live.ticks[bucket] += now - start;
        profile->since = now;
    }
}

#endif
