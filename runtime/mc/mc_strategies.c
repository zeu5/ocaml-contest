/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*   OCaml Multicore Model Checker — Built-in Strategies                  */
/*   (random, pct, fair-pct, replay)                                      */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mc_internal.h"

static void strat_free_state(void *state) { free(state); }

static void strat_noop_teardown_iter(void *state, uint64_t iter, int rc)
{
  (void)state; (void)iter; (void)rc;
}

static caml_mc_action_t strat_noop_update_event(void *state,
                                                const caml_mc_event_t *ev)
{
  (void)state; (void)ev;
  return MC_ACTION_CONTINUE;
}

/* =========================================================================
 * 1. Random Strategy
 * ========================================================================= */

typedef struct {
  uint64_t base_seed;
  uint64_t max_iterations;
  uint64_t rng;
} strat_random_state_t;

static void strat_random_init(void *vstate, const caml_mc_config_t *cfg)
{
  strat_random_state_t *st = (strat_random_state_t *)vstate;
  st->base_seed = cfg->seed ? cfg->seed : 1;
  st->max_iterations = cfg->iterations > 0 ? cfg->iterations : 1;
  st->rng = st->base_seed;
}

static bool strat_random_has_next(void *vstate, uint64_t iteration)
{
  strat_random_state_t *st = (strat_random_state_t *)vstate;
  return iteration <= st->max_iterations;
}

static void strat_random_init_iter(void *vstate, uint64_t iteration)
{
  strat_random_state_t *st = (strat_random_state_t *)vstate;
  st->rng = st->base_seed + (iteration > 0 ? iteration - 1 : 0);
  if (st->rng == 0) st->rng = 1;
}

static caml_mc_choice_t strat_random_next_task(void *vstate,
                                               const int *runnable, int count,
                                               int current_dom, uint64_t step)
{
  strat_random_state_t *st = (strat_random_state_t *)vstate;
  (void)current_dom; (void)step;
  uint64_t idx = mc_rng_range(&st->rng, (uint64_t)count);
  return mc_make_choice(runnable[idx]);
}

static void caml_mc_random_setup(caml_mc_strategy_t *strat)
{
  strat->name = "random";
  strat->state = calloc(1, sizeof(strat_random_state_t));
  strat->init = strat_random_init;
  strat->teardown = strat_free_state;
  strat->has_next_iteration = strat_random_has_next;
  strat->init_iteration = strat_random_init_iter;
  strat->teardown_iteration = strat_noop_teardown_iter;
  strat->update_event = strat_noop_update_event;
  strat->next_task = strat_random_next_task;
}

/* =========================================================================
 * 2. PCT & Fair-PCT Strategy
 * ========================================================================= */

#define PCT_MAX_DEPTH 32

typedef struct {
  uint64_t base_seed;
  uint64_t max_iterations;
  int depth;
  bool fair;
  uint64_t fair_prefix;
  uint64_t est_steps;

  uint64_t rng;
  uint64_t choice_step;
  int priority[MC_MAX_DOMAINS];
  int next_low_priority;
  uint64_t change_points[PCT_MAX_DEPTH];
  int num_change_points;
} strat_pct_state_t;

static void strat_pct_assign_priority(strat_pct_state_t *st, int dom_id)
{
  if (dom_id < 0 || dom_id >= MC_MAX_DOMAINS) return;
  st->priority[dom_id] = st->depth + (int)(mc_rng_next(&st->rng) & 0x3fffffff);
}

static void strat_pct_init(void *vstate, const caml_mc_config_t *cfg)
{
  strat_pct_state_t *st = (strat_pct_state_t *)vstate;
  st->base_seed = cfg->seed ? cfg->seed : 1;
  st->max_iterations = cfg->iterations > 0 ? cfg->iterations : 1;
  int d = cfg->pct_depth;
  if (d < 1) d = 1;
  if (d > PCT_MAX_DEPTH) d = PCT_MAX_DEPTH;
  st->depth = d;
  st->fair_prefix = cfg->fair_prefix > 0 ? cfg->fair_prefix : 1000;
  st->est_steps = cfg->pct_steps > 0 ? cfg->pct_steps : 50;
}

static bool strat_pct_has_next(void *vstate, uint64_t iteration)
{
  strat_pct_state_t *st = (strat_pct_state_t *)vstate;
  return iteration <= st->max_iterations;
}

static void strat_pct_init_iter(void *vstate, uint64_t iteration)
{
  strat_pct_state_t *st = (strat_pct_state_t *)vstate;
  st->rng = st->base_seed + (iteration > 0 ? iteration - 1 : 0);
  if (st->rng == 0) st->rng = 1;
  st->choice_step = 0;
  st->next_low_priority = st->depth - 1;
  for (int i = 0; i < MC_MAX_DOMAINS; i++) st->priority[i] = -1;
  strat_pct_assign_priority(st, 0);

  st->num_change_points = st->depth - 1;
  for (int i = 0; i < st->num_change_points; i++) {
    st->change_points[i] = 1 + mc_rng_range(&st->rng, st->est_steps);
  }
}

static caml_mc_action_t strat_pct_update_event(void *vstate,
                                               const caml_mc_event_t *ev)
{
  strat_pct_state_t *st = (strat_pct_state_t *)vstate;
  if (ev && ev->kind == MC_EV_DOMAIN_SPAWN) {
    strat_pct_assign_priority(st, (int)ev->addr);
  }
  return MC_ACTION_CONTINUE;
}

static caml_mc_choice_t strat_pct_next_task(void *vstate,
                                            const int *runnable, int count,
                                            int current_dom, uint64_t step)
{
  strat_pct_state_t *st = (strat_pct_state_t *)vstate;

  if (st->fair && step >= st->fair_prefix) {
    return mc_make_choice(runnable[mc_rng_range(&st->rng, (uint64_t)count)]);
  }

  st->choice_step++;

  if (current_dom >= 0 && current_dom < MC_MAX_DOMAINS) {
    for (int i = 0; i < st->num_change_points; i++) {
      if (st->change_points[i] == st->choice_step && st->next_low_priority >= 0) {
        st->priority[current_dom] = st->next_low_priority--;
        st->change_points[i] = UINT64_MAX;
        break;
      }
    }
  }

  int best_dom = runnable[0];
  int best_prio = st->priority[best_dom];
  for (int i = 1; i < count; i++) {
    int d = runnable[i];
    if (st->priority[d] < 0) strat_pct_assign_priority(st, d);
    if (st->priority[d] > best_prio) {
      best_prio = st->priority[d];
      best_dom = d;
    }
  }
  return mc_make_choice(best_dom);
}

static void caml_mc_pct_setup(caml_mc_strategy_t *strat, bool fair)
{
  strat_pct_state_t *pst = (strat_pct_state_t *)calloc(1, sizeof(strat_pct_state_t));
  pst->fair = fair;
  strat->name = fair ? "fair-pct" : "pct";
  strat->state = pst;
  strat->init = strat_pct_init;
  strat->teardown = strat_free_state;
  strat->has_next_iteration = strat_pct_has_next;
  strat->init_iteration = strat_pct_init_iter;
  strat->teardown_iteration = strat_noop_teardown_iter;
  strat->update_event = strat_pct_update_event;
  strat->next_task = strat_pct_next_task;
}

/* =========================================================================
 * 3. Replay Strategy
 * ========================================================================= */

typedef struct {
  int *choices;
  size_t len;
  size_t pos;
  uint64_t fallback_rng;
} strat_replay_state_t;

static void strat_replay_init(void *vstate, const caml_mc_config_t *cfg)
{
  strat_replay_state_t *st = (strat_replay_state_t *)vstate;
  st->choices = NULL;
  st->len = 0;
  st->pos = 0;
  st->fallback_rng = cfg->seed ? cfg->seed : 1;

  if (cfg->trace_in == NULL || cfg->trace_in[0] == '\0') {
    fprintf(stderr, "[ocaml_mc] replay strategy requires trace_in=<path>\n");
    exit(CAML_MC_EXIT_REPLAY_ERR);
  }
  FILE *f = fopen(cfg->trace_in, "r");
  if (!f) {
    fprintf(stderr, "[ocaml_mc] failed to open trace_in '%s': %s\n",
            cfg->trace_in, strerror(errno));
    exit(CAML_MC_EXIT_REPLAY_ERR);
  }

  size_t cap = 1024;
  st->choices = (int *)malloc(cap * sizeof(int));
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
    int dom_id = -1;
    if (sscanf(line, "%d", &dom_id) == 1) {
      if (st->len == cap) {
        cap *= 2;
        st->choices = (int *)realloc(st->choices, cap * sizeof(int));
      }
      st->choices[st->len++] = dom_id;
    }
  }
  fclose(f);
}

static void strat_replay_teardown(void *vstate)
{
  strat_replay_state_t *st = (strat_replay_state_t *)vstate;
  free(st->choices);
  free(st);
}

static bool strat_replay_has_next(void *vstate, uint64_t iteration)
{
  (void)vstate;
  return iteration <= 1;
}

static void strat_replay_init_iter(void *vstate, uint64_t iteration)
{
  strat_replay_state_t *st = (strat_replay_state_t *)vstate;
  (void)iteration;
  st->pos = 0;
}

static caml_mc_choice_t strat_replay_next_task(void *vstate,
                                               const int *runnable, int count,
                                               int current_dom, uint64_t step)
{
  strat_replay_state_t *st = (strat_replay_state_t *)vstate;
  (void)current_dom; (void)step;
  if (st->pos < st->len) {
    int want = st->choices[st->pos++];
    for (int i = 0; i < count; i++) {
      if (runnable[i] == want) return mc_make_choice(want);
    }
    fprintf(stderr,
            "[ocaml_mc] replay divergence at choice %zu: wanted domain %d, "
            "not runnable\n",
            st->pos - 1, want);
    exit(CAML_MC_EXIT_REPLAY_ERR);
  }
  return mc_make_choice(runnable[mc_rng_range(&st->fallback_rng, (uint64_t)count)]);
}

static void caml_mc_replay_setup(caml_mc_strategy_t *strat)
{
  strat->name = "replay";
  strat->state = calloc(1, sizeof(strat_replay_state_t));
  strat->init = strat_replay_init;
  strat->teardown = strat_replay_teardown;
  strat->has_next_iteration = strat_replay_has_next;
  strat->init_iteration = strat_replay_init_iter;
  strat->teardown_iteration = strat_noop_teardown_iter;
  strat->update_event = strat_noop_update_event;
  strat->next_task = strat_replay_next_task;
}
