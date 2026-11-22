#ifndef SATURNLLR_HOST_SAMPLER_H
#define SATURNLLR_HOST_SAMPLER_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct SaturnHostSampler SaturnHostSampler;

SaturnHostSampler *saturn_host_sampler_start(void);
void saturn_host_sampler_stop(SaturnHostSampler *sampler);
void saturn_host_sampler_destroy(SaturnHostSampler *sampler);
bool saturn_host_sampler_report(FILE *out, SaturnHostSampler *sampler, uint64_t begin, uint64_t end);

#endif
