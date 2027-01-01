// SPDX-License-Identifier: MIT
#ifndef ENGINE_HTTP_FAIRNESS_H
#define ENGINE_HTTP_FAIRNESS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

typedef struct HttpFairJob {
  struct HttpFairJob *next;
  unsigned ceiling, demand, allowance, active;
  bool starting;
  _Atomic uint64_t soft_cap_bps;
  uint64_t received, sampled_bytes, remaining, rate_bps;
  unsigned slow_samples, recovery_samples;
  bool needs_floor, yielding;
} HttpFairJob;

typedef struct {
  unsigned allowance, jobs;
  bool at_capacity, split_held, reclaim_needed;
} HttpFairStatus;

/* Track origin occupancy across jobs while their ordinary fair slots are held. */
typedef struct HttpOriginLease {
  struct HttpOriginLease *next;
  char origin[65];
} HttpOriginLease;
unsigned http_origin_load(const char *origin);
void http_origin_enter(HttpOriginLease *lease, const char *origin);
void http_origin_leave(HttpOriginLease *lease);

/* Callers own the registration until all their worker threads have joined. */
bool http_fairness_join(HttpFairJob *job, unsigned ceiling, uint64_t received);
void http_fairness_leave(HttpFairJob *job);
/* remaining is UINT64_MAX until the origin supplies a length. */
void http_fairness_update(HttpFairJob *job, unsigned demand, bool starting,
                          uint64_t received, uint64_t remaining, int64_t now);
HttpFairStatus http_fairness_status(const HttpFairJob *job);
/* Hold a slot until the request's easy handle has been removed from curl. */
bool http_fairness_acquire(HttpFairJob *job, bool splitting);
void http_fairness_release(HttpFairJob *job);

#endif
