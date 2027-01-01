// SPDX-License-Identifier: MIT
#include "http_fairness.h"
#include "../platform/thread.h"
#include "../utils/config.h"

#include <threads.h>
#include <string.h>
#include <stdio.h>

static once_flag once = ONCE_FLAG_INIT;
static dm_mutex_t mutex;
static bool initialized;
static HttpFairJob *jobs;
static HttpOriginLease *origins;

unsigned http_origin_load(const char *origin) {
  unsigned active = 0;
  dm_mutex_lock(&mutex);
  for (HttpOriginLease *lease = origins; lease; lease = lease->next)
    active += !strcmp(lease->origin, origin);
  dm_mutex_unlock(&mutex);
  return active;
}

void http_origin_enter(HttpOriginLease *lease, const char *origin) {
  dm_mutex_lock(&mutex);
  if (!origin[0]) {
    dm_mutex_unlock(&mutex);
    return;
  }
  if (!lease->origin[0]) {
    lease->next = origins;
    origins = lease;
  }
  snprintf(lease->origin, sizeof(lease->origin), "%s", origin);
  dm_mutex_unlock(&mutex);
}

void http_origin_leave(HttpOriginLease *lease) {
  dm_mutex_lock(&mutex);
  HttpOriginLease **link = &origins;
  while (*link && *link != lease)
    link = &(*link)->next;
  if (*link)
    *link = lease->next;
  lease->origin[0] = 0;
  dm_mutex_unlock(&mutex);
}

static unsigned stream_budget, active_streams, job_count;
static int64_t sampled_at;
static uint64_t observed_link_bps, overlap_link_bps;

enum { SAMPLE_MS = 250, BULK_STREAMS = 8, MIB = 1024 * 1024 };

static void init(void) {
  initialized = dm_mutex_init(&mutex) == 0;
}

/* First grant one slot to each runnable job. Distribute spare slots in
 * rounds, skipping jobs that cannot use them. New jobs get the odd slot. */
static void allocate(void) {
  unsigned runnable = 0;
  stream_budget = 0;
  for (HttpFairJob *job = jobs; job; job = job->next) {
    job->allowance = 0;
    if (job->demand)
      runnable++;
    if (job->ceiling > stream_budget)
      stream_budget = job->ceiling;
  }
  if (runnable > stream_budget)
    stream_budget = runnable;

  unsigned free_slots = stream_budget;
  while (free_slots) {
    unsigned before = free_slots;
    for (HttpFairJob *job = jobs; job && free_slots; job = job->next) {
      if (job->allowance < job->demand &&
          (!job->yielding || job->allowance < BULK_STREAMS)) {
        job->allowance++;
        free_slots--;
      }
    }
    if (free_slots == before)
      break;
  }
}

static bool sample_rates(int64_t now) {
  if (!sampled_at) {
    sampled_at = now;
    return false;
  }
  int64_t elapsed = now - sampled_at;
  if (elapsed < SAMPLE_MS)
    return false;
  sampled_at = now;
  uint64_t aggregate = 0;
  for (HttpFairJob *job = jobs; job; job = job->next) {
    uint64_t delta = job->received >= job->sampled_bytes
                         ? job->received - job->sampled_bytes : 0;
    job->sampled_bytes = job->received;
    job->rate_bps = delta * 1000 / (uint64_t)elapsed;
    aggregate += job->rate_bps;
  }
  /* Rise quickly as connections ramp up, and smooth short idle intervals. */
  if (aggregate >= observed_link_bps)
    observed_link_bps = aggregate - (aggregate - observed_link_bps) / 4;
  else
    observed_link_bps -= (observed_link_bps - aggregate) / 8;
  return true;
}

static bool has_priority_over(const HttpFairJob *small, const HttpFairJob *bulk) {
  if (!small->demand || !bulk->demand || !small->remaining ||
      small->remaining == UINT64_MAX)
    return false;
  uint64_t bulk_size = bulk->remaining == UINT64_MAX ? bulk->received : bulk->remaining;
  return (small->remaining < 20 * MIB && small->remaining <= bulk_size / 2) ||
         small->remaining <= bulk_size / 4;
}

static void update_floor(HttpFairJob *job, uint64_t link, bool has_fast_peer) {
  if (!job->demand || !job->remaining || !link) {
    job->slow_samples = job->recovery_samples = 0;
    job->needs_floor = false;
    return;
  }
  if (!job->needs_floor) {
    if (has_fast_peer && job->rate_bps <= link / 5 * 2)
      job->needs_floor = ++job->slow_samples >= 2;
    else
      job->slow_samples = 0;
  } else if (job->rate_bps >= link / 2 + link / 10 || !has_fast_peer) {
    if (++job->recovery_samples >= 5) {
      job->needs_floor = false;
      job->slow_samples = job->recovery_samples = 0;
    }
  } else {
    job->recovery_samples = 0;
  }
}

static void update_pacing(bool sampled) {
  unsigned yielding = 0;
  uint64_t previous_budget = 0;
  for (HttpFairJob *job = jobs; job; job = job->next) {
    job->yielding = false;
    for (const HttpFairJob *peer = jobs; peer; peer = peer->next) {
      if (peer != job && has_priority_over(peer, job)) {
        job->yielding = true;
        yielding++;
        previous_budget += atomic_load(&job->soft_cap_bps);
        break;
      }
    }
  }
  if (!yielding) {
    overlap_link_bps = 0;
    for (HttpFairJob *job = jobs; job; job = job->next) {
      update_floor(job, 0, false);
      atomic_store(&job->soft_cap_bps, 0);
    }
    return;
  }
  /* Pacing itself can lower measured throughput. Rebase down only after the
   * rolling aggregate falls well below what the bulk jobs alone could use. */
  if (observed_link_bps > overlap_link_bps ||
      (sampled && observed_link_bps < previous_budget - previous_budget / 4))
    overlap_link_bps = observed_link_bps;

  uint64_t link = overlap_link_bps;
  uint64_t global = config_get_max_speed_bytes_per_sec();
  if (global && global < link)
    link = global;
  bool tighten = false, tail = false;
  for (HttpFairJob *job = jobs; job; job = job->next) {
    bool protected = false;
    uint64_t peer_rate = 0;
    for (const HttpFairJob *peer = jobs; peer; peer = peer->next) {
      if (peer == job || !has_priority_over(job, peer))
        continue;
      protected = true;
      peer_rate += peer->rate_bps;
    }
    /* Keep the floor while bulk traffic responds to the tighter cap. */
    bool has_fast_peer = peer_rate >= link / (job->needs_floor ? 10 : 3);
    if (sampled || !protected)
      update_floor(job, protected ? link : 0, has_fast_peer);
    if (protected) {
      tighten |= job->needs_floor;
      tail |= job->remaining <= 2 * MIB;
    }
  }

  unsigned bulk_percent = tighten ? 25 : tail ? 35 : 60;
  uint64_t cap = (link / 100) * bulk_percent / yielding;
  for (HttpFairJob *job = jobs; job; job = job->next)
    atomic_store(&job->soft_cap_bps, job->yielding && link ? (cap ? cap : 1) : 0);
}

static bool split_held(const HttpFairJob *job) {
  /* Jobs join at the head. A transfer yields startup priority only to
   * jobs that joined after it. */
  for (const HttpFairJob *other = jobs; other && other != job; other = other->next)
    if (other->starting && other->demand)
      return true;
  return false;
}

bool http_fairness_join(HttpFairJob *job, unsigned ceiling, uint64_t received) {
  call_once(&once, init);
  if (!initialized)
    return false;
  dm_mutex_lock(&mutex);
  *job = (HttpFairJob){.next = jobs, .ceiling = ceiling, .demand = 1, .starting = true,
                       .remaining = UINT64_MAX, .received = received, .sampled_bytes = received};
  atomic_init(&job->soft_cap_bps, 0);
  jobs = job;
  job_count++;
  allocate();
  dm_mutex_unlock(&mutex);
  return true;
}

void http_fairness_leave(HttpFairJob *job) {
  dm_mutex_lock(&mutex);
  HttpFairJob **link = &jobs;
  while (*link != job)
    link = &(*link)->next;
  *link = job->next;
  job_count--;
  if (!jobs) {
    observed_link_bps = 0;
    sampled_at = 0;
  }
  update_pacing(false);
  allocate();
  dm_mutex_unlock(&mutex);
}

void http_fairness_update(HttpFairJob *job, unsigned demand, bool starting,
                          uint64_t received, uint64_t remaining, int64_t now) {
  dm_mutex_lock(&mutex);
  job->demand = demand;
  job->received = received;
  job->remaining = remaining;
  job->starting = starting;
  update_pacing(sample_rates(now));
  allocate();
  dm_mutex_unlock(&mutex);
}

HttpFairStatus http_fairness_status(const HttpFairJob *job) {
  dm_mutex_lock(&mutex);
  HttpFairStatus status = {.allowance = job->allowance, .jobs = job_count,
                           .at_capacity = active_streams >= stream_budget,
                           .split_held = split_held(job)};
  if (status.at_capacity && job->active > job->allowance) {
    for (const HttpFairJob *other = jobs; other; other = other->next) {
      if (other != job && other->active < other->allowance) {
        status.reclaim_needed = true;
        break;
      }
    }
  }
  dm_mutex_unlock(&mutex);
  return status;
}

bool http_fairness_acquire(HttpFairJob *job, bool splitting) {
  dm_mutex_lock(&mutex);
  bool granted = job->active < job->allowance && active_streams < stream_budget &&
                 (!splitting || !split_held(job));
  if (granted) {
    job->active++;
    active_streams++;
  }
  dm_mutex_unlock(&mutex);
  return granted;
}

void http_fairness_release(HttpFairJob *job) {
  dm_mutex_lock(&mutex);
  job->active--;
  active_streams--;
  dm_mutex_unlock(&mutex);
}
