#ifndef SATURNLLR_PERF_QUERY_H
#define SATURNLLR_PERF_QUERY_H

#include "perf_report.h"

typedef struct SaturnPerfQuery SaturnPerfQuery;
typedef bool (*SaturnReviewCapture)(void *, const SaturnMachine *, const char *);
typedef void (*SaturnReviewReleaseInput)(void *);

SaturnPerfQuery *saturn_perf_query_open(unsigned port);
void saturn_perf_query_poll(SaturnPerfQuery *, const SaturnMachine *, SaturnHostSampler *);
void saturn_perf_query_review(SaturnPerfQuery *, bool paused, SaturnReviewCapture, SaturnReviewReleaseInput, void *);
bool saturn_perf_query_paused(const SaturnPerfQuery *);
bool saturn_perf_query_quit(const SaturnPerfQuery *);
void saturn_perf_query_close(SaturnPerfQuery *);

#endif
