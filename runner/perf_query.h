#ifndef SATURNLLR_PERF_QUERY_H
#define SATURNLLR_PERF_QUERY_H

#include "perf_report.h"

typedef struct SaturnPerfQuery SaturnPerfQuery;
typedef bool (*SaturnReviewCapture)(void *, const SaturnMachine *, const char *);
typedef void (*SaturnReviewReleaseInput)(void *);

#if SATURNLLR_DEBUG_RINGS
SaturnPerfQuery *saturn_perf_query_open(unsigned port);
void saturn_perf_query_poll(SaturnPerfQuery *, const SaturnMachine *, SaturnHostSampler *);
void saturn_perf_query_review(SaturnPerfQuery *, bool paused, SaturnReviewCapture, SaturnReviewReleaseInput, void *);
bool saturn_perf_query_paused(const SaturnPerfQuery *);
bool saturn_perf_query_quit(const SaturnPerfQuery *);
void saturn_perf_query_close(SaturnPerfQuery *);
#else
static inline SaturnPerfQuery *saturn_perf_query_open(unsigned port) { (void)port; return NULL; }
static inline void saturn_perf_query_poll(SaturnPerfQuery *q,const SaturnMachine *m,SaturnHostSampler *s) { (void)q;(void)m;(void)s; }
static inline void saturn_perf_query_review(SaturnPerfQuery *q,bool p,SaturnReviewCapture c,SaturnReviewReleaseInput r,void *u) { (void)q;(void)p;(void)c;(void)r;(void)u; }
static inline bool saturn_perf_query_paused(const SaturnPerfQuery *q) { (void)q;return false; }
static inline bool saturn_perf_query_quit(const SaturnPerfQuery *q) { (void)q;return false; }
static inline void saturn_perf_query_close(SaturnPerfQuery *q) { (void)q; }
#endif

#endif
