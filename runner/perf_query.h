#ifndef SATURNLLR_PERF_QUERY_H
#define SATURNLLR_PERF_QUERY_H

#include "perf_report.h"

typedef struct SaturnPerfQuery SaturnPerfQuery;

SaturnPerfQuery *saturn_perf_query_open(unsigned port);
void saturn_perf_query_poll(SaturnPerfQuery *, const SaturnMachine *, SaturnHostSampler *);
void saturn_perf_query_close(SaturnPerfQuery *);

#endif
