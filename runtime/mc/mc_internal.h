/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*   OCaml Multicore Model Checker — Internal Shared Definitions          */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

#ifndef CAML_MC_INTERNAL_H
#define CAML_MC_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>
#include "caml/mc.h"

#define MC_MAX_DOMAINS 256
#define MC_MAX_SYNC_OBJS 4096

/* SplitMix64 deterministic PRNG */
static inline uint64_t mc_rng_next(uint64_t *state)
{
  uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

static inline uint64_t mc_rng_range(uint64_t *state, uint64_t bound)
{
  if (bound <= 1) return 0;
  return mc_rng_next(state) % bound;
}

static inline caml_mc_choice_t mc_make_choice(int dom_id)
{
  caml_mc_choice_t c;
  c.next_dom = dom_id;
  c.action = MC_ACTION_CONTINUE;
  c.has_value = false;
  c.injected_value = 0;
  return c;
}

/* Strategy constructors implemented in runtime/mc/ */
static void caml_mc_random_setup(caml_mc_strategy_t *strat);
static void caml_mc_pct_setup(caml_mc_strategy_t *strat, bool fair);
static void caml_mc_replay_setup(caml_mc_strategy_t *strat);
static void caml_mc_trust_setup(caml_mc_strategy_t *strat);

#endif /* CAML_MC_INTERNAL_H */
