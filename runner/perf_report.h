#ifndef SATURNLLR_PERF_REPORT_H
#define SATURNLLR_PERF_REPORT_H

#include "saturnllr/perf.h"
#include "host_sampler.h"

#include <stdio.h>

typedef struct {
    uint64_t first, count;
} SaturnPerfWindow;

bool saturn_perf_parse_window(const char *text, SaturnPerfWindow *window);
bool saturn_perf_report(FILE *output, const SaturnMachine *machine, SaturnHostSampler *sampler, SaturnPerfWindow window);

#endif
