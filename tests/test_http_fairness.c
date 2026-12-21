#include "../src/engine/http_fairness.h"
#include <criterion/criterion.h>

Test(http_fairness, lends_idle_slots_and_reclaims_a_fair_share) {
  HttpFairJob large = {0}, peer = {0};
  cr_assert(http_fairness_join(&large, 16, 0));
  http_fairness_update(&large, 16, false, 0, UINT64_MAX, 0);
  for (unsigned i = 0; i < 16; i++)
    cr_assert(http_fairness_acquire(&large, true));

  cr_assert(http_fairness_join(&peer, 16, 0));
  cr_assert_eq(http_fairness_status(&large).allowance, 15);
  cr_assert(http_fairness_status(&large).reclaim_needed);
  cr_assert(!http_fairness_acquire(&peer, false));
  http_fairness_release(&large);
  cr_assert(http_fairness_acquire(&peer, false));
  cr_assert(!http_fairness_status(&large).reclaim_needed);

  http_fairness_update(&peer, 16, false, 0, UINT64_MAX, 0);
  cr_assert_eq(http_fairness_status(&large).allowance, 8);
  cr_assert_eq(http_fairness_status(&peer).allowance, 8);
  http_fairness_update(&peer, 1, false, 0, UINT64_MAX, 0);
  cr_assert_eq(http_fairness_status(&large).allowance, 15);
  http_fairness_release(&peer);
  http_fairness_leave(&peer);
  cr_assert_eq(http_fairness_status(&large).allowance, 16);
  for (unsigned i = 0; i < 15; i++)
    http_fairness_release(&large);
  http_fairness_leave(&large);
}

Test(http_fairness, newcomer_blocks_new_splits_until_productive) {
  HttpFairJob large = {0}, peer = {0};
  cr_assert(http_fairness_join(&large, 8, 0));
  cr_assert(http_fairness_join(&peer, 8, 0));
  http_fairness_update(&large, 8, true, 0, UINT64_MAX, 0);
  http_fairness_update(&peer, 4, true, 0, UINT64_MAX, 0);
  cr_assert(!http_fairness_acquire(&large, true));
  cr_assert(http_fairness_acquire(&peer, true));
  http_fairness_update(&peer, 0, false, 0, UINT64_MAX, 0); // unproductive peer entered cooldown
  cr_assert(http_fairness_acquire(&large, true));
  http_fairness_release(&large);
  http_fairness_release(&peer);
  http_fairness_leave(&peer);
  http_fairness_leave(&large);
}

Test(http_fairness, low_settings_still_allow_one_stream_per_active_job) {
  HttpFairJob first = {0}, second = {0};
  cr_assert(http_fairness_join(&first, 1, 0));
  cr_assert(http_fairness_join(&second, 1, 0));
  cr_assert(http_fairness_acquire(&first, false));
  cr_assert(http_fairness_acquire(&second, false));
  http_fairness_release(&first);
  http_fairness_release(&second);
  http_fairness_leave(&second);
  http_fairness_leave(&first);
}

enum { MIB = 1024 * 1024 };

Test(http_fairness, protects_a_slow_peer_and_restores_bulk_admission_at_completion) {
  HttpFairJob bulk = {0}, small = {0};
  cr_assert(http_fairness_join(&bulk, 16, 0));
  http_fairness_update(&bulk, 16, false, 0, 96 * MIB, 1000);
  http_fairness_update(&bulk, 16, false, 3 * MIB, 93 * MIB, 1250);
  cr_assert_eq(atomic_load(&bulk.soft_cap_bps), 0);

  cr_assert(http_fairness_join(&small, 16, 0));
  http_fairness_update(&small, 1, false, 0, 17 * MIB, 1251);
  uint64_t initial_cap = atomic_load(&bulk.soft_cap_bps);
  cr_assert(initial_cap > 0);
  cr_assert_eq(http_fairness_status(&bulk).allowance, 8);
  cr_assert(http_fairness_acquire(&small, false));
  cr_assert_eq(atomic_load(&small.soft_cap_bps), 0);

  http_fairness_update(&bulk, 16, false, 5 * MIB, 91 * MIB, 1500);
  http_fairness_update(&bulk, 16, false, 7 * MIB, 89 * MIB, 1750);
  uint64_t tightened_cap = atomic_load(&bulk.soft_cap_bps);
  cr_assert(tightened_cap > 0 && tightened_cap < initial_cap);

  for (unsigned i = 1; i <= 5; i++) {
    int64_t now = 1750 + 250 * i;
    http_fairness_update(&small, 1, false, 2 * MIB * i, (17 - 2 * i) * MIB, now - 1);
    http_fairness_update(&bulk, 16, false, 7 * MIB + i * MIB / 2, 88 * MIB, now);
  }
  cr_assert(atomic_load(&bulk.soft_cap_bps) > tightened_cap);

  http_fairness_release(&small);
  http_fairness_update(&small, 0, false, 17 * MIB, 0, 3001);
  cr_assert_eq(atomic_load(&bulk.soft_cap_bps), 0);
  cr_assert_eq(http_fairness_status(&bulk).allowance, 16);
  http_fairness_leave(&small);
  http_fairness_leave(&bulk);
}

Test(http_fairness, bulk_jobs_share_one_budget_while_a_tail_can_use_it) {
  HttpFairJob bulk = {0}, peer = {0}, tail = {0};
  cr_assert(http_fairness_join(&bulk, 16, 0));
  http_fairness_update(&bulk, 16, false, 0, 96 * MIB, 1000);
  http_fairness_update(&bulk, 16, false, 3 * MIB, 93 * MIB, 1250);
  cr_assert(http_fairness_join(&tail, 4, 0));
  http_fairness_update(&tail, 1, false, 0, MIB, 1251);
  uint64_t budget = atomic_load(&bulk.soft_cap_bps);
  cr_assert(budget > 0);

  cr_assert(http_fairness_join(&peer, 16, 0));
  http_fairness_update(&peer, 16, false, 0, 96 * MIB, 1252);
  cr_assert_eq(atomic_load(&peer.soft_cap_bps), atomic_load(&bulk.soft_cap_bps));
  cr_assert(atomic_load(&peer.soft_cap_bps) > 0);
  cr_assert(atomic_load(&peer.soft_cap_bps) + atomic_load(&bulk.soft_cap_bps) <= budget);

  http_fairness_update(&tail, 0, false, 0, MIB, 1253); // origin cooldown
  cr_assert_eq(atomic_load(&bulk.soft_cap_bps), 0);
  cr_assert_eq(atomic_load(&peer.soft_cap_bps), 0);
  http_fairness_leave(&tail);
  http_fairness_leave(&peer);
  http_fairness_leave(&bulk);
}

Test(http_fairness, lowers_the_budget_when_the_shared_link_slows) {
  HttpFairJob bulk = {0}, small = {0};
  cr_assert(http_fairness_join(&bulk, 16, 0));
  http_fairness_update(&bulk, 16, false, 0, 96 * MIB, 1000);
  http_fairness_update(&bulk, 16, false, 3 * MIB, 93 * MIB, 1250);
  cr_assert(http_fairness_join(&small, 4, 0));
  http_fairness_update(&small, 1, false, 0, 17 * MIB, 1251);
  cr_assert(atomic_load(&bulk.soft_cap_bps) > MIB);

  for (unsigned i = 1; i <= 40; i++) {
    uint64_t received = 3 * MIB + i * MIB / 4;
    http_fairness_update(&bulk, 16, false, received, 96 * MIB - received, 1250 + 250 * i);
  }
  cr_assert(atomic_load(&bulk.soft_cap_bps) < MIB,
            "bulk pacing still assumes the link's original capacity");
  http_fairness_leave(&small);
  http_fairness_leave(&bulk);
}
