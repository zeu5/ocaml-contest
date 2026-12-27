/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*   OCaml Multicore Model Checker (caml_mc)                              */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

#define CAML_INTERNALS

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "caml/domain_state.h"
#include "caml/mc.h"
#include "caml/signals.h"

/* =========================================================================
 * Global fast-path flags
 * ========================================================================= */

int caml_mc_enabled = 0;
int caml_mc_full_mode = 0;

/* =========================================================================
 * Configuration & Constants
 * ========================================================================= */

#define MC_MAX_DOMAINS 256
#define MC_MAX_SYNC_OBJS 4096
#define MC_EXIT_DEADLOCK 42
#define MC_EXIT_MAX_STEPS 43
#define MC_EXIT_REPLAY_ERR 44

typedef enum {
  MC_DOM_UNUSED = 0,
  MC_DOM_STARTING,
  MC_DOM_RUNNABLE,
  MC_DOM_BLOCKED_MUTEX,
  MC_DOM_BLOCKED_COND,
  MC_DOM_TERMINATED
} mc_dom_state_t;

typedef struct {
  mc_dom_state_t state;
  bool ready;
  void *wait_obj;
  pthread_cond_t cond;
} mc_domain_t;

typedef struct {
  void *key;
  int owner; /* -1 if unlocked */
  bool waiters[MC_MAX_DOMAINS];
} mc_mutex_entry_t;

typedef struct {
  void *key;
  bool waiters[MC_MAX_DOMAINS];
} mc_cond_entry_t;

/* =========================================================================
 * SplitMix64 PRNG (deterministic, fast, zero external deps)
 * ========================================================================= */

static uint64_t mc_rng_next(uint64_t *state)
{
  uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

static uint64_t mc_rng_range(uint64_t *state, uint64_t bound)
{
  if (bound <= 1) return 0;
  return mc_rng_next(state) % bound;
}

/* =========================================================================
 * Built-in Scheduling Strategies
 * ========================================================================= */

/* --- 1. Random Strategy --- */

typedef struct {
  uint64_t rng;
} strat_random_ctx_t;

static void strat_random_init(void *vctx, uint64_t seed, int pct_depth,
                              uint64_t pct_steps, uint64_t fair_prefix,
                              const char *trace_in)
{
  strat_random_ctx_t *ctx = (strat_random_ctx_t *)vctx;
  (void)pct_depth; (void)pct_steps; (void)fair_prefix; (void)trace_in;
  ctx->rng = seed ? seed : 1;
}

static void strat_noop_destroy(void *vctx) { free(vctx); }
static void strat_noop_spawn(void *vctx, int p, int c) {
  (void)vctx; (void)p; (void)c;
}
static void strat_noop_exit(void *vctx, int d) { (void)vctx; (void)d; }
static void strat_noop_event(void *vctx, const caml_mc_event_t *ev) {
  (void)vctx; (void)ev;
}

static int strat_random_pick(void *vctx, const int *runnable, int count,
                             int current_dom, uint64_t step)
{
  strat_random_ctx_t *ctx = (strat_random_ctx_t *)vctx;
  (void)current_dom; (void)step;
  uint64_t idx = mc_rng_range(&ctx->rng, (uint64_t)count);
  return runnable[idx];
}

/* --- 2. PCT & Fair-PCT Strategy --- */

#define PCT_MAX_DEPTH 32

typedef struct {
  uint64_t rng;
  int depth;
  bool fair;
  uint64_t fair_prefix;
  uint64_t est_steps;
  uint64_t choice_step;
  int priority[MC_MAX_DOMAINS];
  int next_low_priority;
  uint64_t change_points[PCT_MAX_DEPTH];
  int num_change_points;
} strat_pct_ctx_t;

static void strat_pct_assign_priority(strat_pct_ctx_t *ctx, int dom_id)
{
  if (dom_id < 0 || dom_id >= MC_MAX_DOMAINS) return;
  /* Assign a random priority >= depth so lowered priorities (0..depth-1)
     are always strictly lower than initial priorities. */
  ctx->priority[dom_id] = ctx->depth + (int)(mc_rng_next(&ctx->rng) & 0x3fffffff);
}

static void strat_pct_init(void *vctx, uint64_t seed, int pct_depth,
                           uint64_t pct_steps, uint64_t fair_prefix,
                           const char *trace_in)
{
  strat_pct_ctx_t *ctx = (strat_pct_ctx_t *)vctx;
  (void)trace_in;
  ctx->rng = seed ? seed : 1;
  if (pct_depth < 1) pct_depth = 1;
  if (pct_depth > PCT_MAX_DEPTH) pct_depth = PCT_MAX_DEPTH;
  ctx->depth = pct_depth;
  ctx->fair_prefix = fair_prefix > 0 ? fair_prefix : 1000;
  ctx->est_steps = pct_steps > 0 ? pct_steps : 50;
  ctx->next_low_priority = ctx->depth - 1;
  for (int i = 0; i < MC_MAX_DOMAINS; i++) ctx->priority[i] = -1;
  strat_pct_assign_priority(ctx, 0);

  /* Pick (depth - 1) random priority-lowering points in [1, est_steps] */
  ctx->num_change_points = ctx->depth - 1;
  for (int i = 0; i < ctx->num_change_points; i++) {
    ctx->change_points[i] = 1 + mc_rng_range(&ctx->rng, ctx->est_steps);
  }
}

static void strat_pct_on_spawn(void *vctx, int parent_id, int child_id)
{
  strat_pct_ctx_t *ctx = (strat_pct_ctx_t *)vctx;
  (void)parent_id;
  strat_pct_assign_priority(ctx, child_id);
}

static int strat_pct_pick(void *vctx, const int *runnable, int count,
                          int current_dom, uint64_t step)
{
  strat_pct_ctx_t *ctx = (strat_pct_ctx_t *)vctx;

  /* Fair-PCT: after fair_prefix steps, switch to uniform random to ensure
     liveness in spin-loops / busy-waiting programs. */
  if (ctx->fair && step >= ctx->fair_prefix) {
    return runnable[mc_rng_range(&ctx->rng, (uint64_t)count)];
  }

  ctx->choice_step++;

  /* Check if current choice step hits a priority change point */
  if (current_dom >= 0 && current_dom < MC_MAX_DOMAINS) {
    for (int i = 0; i < ctx->num_change_points; i++) {
      if (ctx->change_points[i] == ctx->choice_step && ctx->next_low_priority >= 0) {
        ctx->priority[current_dom] = ctx->next_low_priority--;
        ctx->change_points[i] = UINT64_MAX; /* consume once */
        break;
      }
    }
  }

  /* Pick runnable domain with highest priority */
  int best_dom = runnable[0];
  int best_prio = ctx->priority[best_dom];
  for (int i = 1; i < count; i++) {
    int d = runnable[i];
    if (ctx->priority[d] < 0) strat_pct_assign_priority(ctx, d);
    if (ctx->priority[d] > best_prio) {
      best_prio = ctx->priority[d];
      best_dom = d;
    }
  }
  return best_dom;
}

/* --- 3. Replay Strategy --- */

typedef struct {
  int *choices;
  size_t len;
  size_t pos;
  uint64_t fallback_rng;
} strat_replay_ctx_t;

static void strat_replay_init(void *vctx, uint64_t seed, int pct_depth,
                              uint64_t pct_steps, uint64_t fair_prefix,
                              const char *trace_in)
{
  strat_replay_ctx_t *ctx = (strat_replay_ctx_t *)vctx;
  (void)pct_depth; (void)pct_steps; (void)fair_prefix;
  ctx->choices = NULL;
  ctx->len = 0;
  ctx->pos = 0;
  ctx->fallback_rng = seed ? seed : 1;

  if (trace_in == NULL || trace_in[0] == '\0') {
    fprintf(stderr, "[ocaml_mc] replay strategy requires trace_in=<path>\n");
    exit(MC_EXIT_REPLAY_ERR);
  }
  FILE *f = fopen(trace_in, "r");
  if (!f) {
    fprintf(stderr, "[ocaml_mc] failed to open trace_in '%s': %s\n",
            trace_in, strerror(errno));
    exit(MC_EXIT_REPLAY_ERR);
  }

  size_t cap = 1024;
  ctx->choices = (int *)malloc(cap * sizeof(int));
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
    int dom_id = -1;
    if (sscanf(line, "%d", &dom_id) == 1) {
      if (ctx->len == cap) {
        cap *= 2;
        ctx->choices = (int *)realloc(ctx->choices, cap * sizeof(int));
      }
      ctx->choices[ctx->len++] = dom_id;
    }
  }
  fclose(f);
}

static void strat_replay_destroy(void *vctx)
{
  strat_replay_ctx_t *ctx = (strat_replay_ctx_t *)vctx;
  free(ctx->choices);
  free(ctx);
}

static int strat_replay_pick(void *vctx, const int *runnable, int count,
                             int current_dom, uint64_t step)
{
  strat_replay_ctx_t *ctx = (strat_replay_ctx_t *)vctx;
  (void)current_dom; (void)step;
  if (ctx->pos < ctx->len) {
    int want = ctx->choices[ctx->pos++];
    for (int i = 0; i < count; i++) {
      if (runnable[i] == want) return want;
    }
    fprintf(stderr,
            "[ocaml_mc] replay divergence at choice %zu: wanted domain %d, "
            "not runnable\n",
            ctx->pos - 1, want);
    exit(MC_EXIT_REPLAY_ERR);
  }
  return runnable[mc_rng_range(&ctx->fallback_rng, (uint64_t)count)];
}

/* =========================================================================
 * Central Model Checker State
 * ========================================================================= */

static struct {
  pthread_mutex_t lock;
  pthread_cond_t start_cond;

  mc_domain_t domains[MC_MAX_DOMAINS];
  int max_dom_seen;
  int active_dom;
  int live_domains;

  mc_mutex_entry_t mutexes[MC_MAX_SYNC_OBJS];
  int num_mutexes;
  mc_cond_entry_t conds[MC_MAX_SYNC_OBJS];
  int num_conds;

  uint64_t step_count;
  uint64_t max_steps;
  uint64_t seed;
  int pct_depth;
  uint64_t pct_steps;
  uint64_t fair_prefix;
  int verbose;

  FILE *trace_out_fp;
  char trace_out_path[512];
  char trace_in_path[512];

  caml_mc_strategy_t strategy;
} mc;

/* =========================================================================
 * Helpers
 * ========================================================================= */

static const char *event_kind_name(caml_mc_event_kind_t k)
{
  switch (k) {
    case MC_EV_DOMAIN_SPAWN:     return "DOMAIN_SPAWN";
    case MC_EV_DOMAIN_EXIT:      return "DOMAIN_EXIT";
    case MC_EV_YIELD:            return "YIELD";
    case MC_EV_READ:             return "READ";
    case MC_EV_WRITE:            return "WRITE";
    case MC_EV_ATOMIC_LOAD:      return "ATOMIC_LOAD";
    case MC_EV_ATOMIC_EXCHANGE:  return "ATOMIC_EXCHANGE";
    case MC_EV_ATOMIC_CAS:       return "ATOMIC_CAS";
    case MC_EV_ATOMIC_FETCH_ADD: return "ATOMIC_FETCH_ADD";
    case MC_EV_MUTEX_LOCK:       return "MUTEX_LOCK";
    case MC_EV_MUTEX_TRY_LOCK:   return "MUTEX_TRY_LOCK";
    case MC_EV_MUTEX_UNLOCK:     return "MUTEX_UNLOCK";
    case MC_EV_COND_WAIT:        return "COND_WAIT";
    case MC_EV_COND_SIGNAL:      return "COND_SIGNAL";
    case MC_EV_COND_BROADCAST:   return "COND_BROADCAST";
    default:                     return "NONE";
  }
}

static int current_dom_id(void)
{
  return Caml_state->unique_id;
}

static void record_choice_locked(int chosen_dom, const caml_mc_event_t *ev)
{
  if (mc.trace_out_fp) {
    fprintf(mc.trace_out_fp, "%d # step=%" PRIu64 " from=%d ev=%s addr=0x%" PRIxPTR "\n",
            chosen_dom, mc.step_count,
            ev ? ev->dom_id : -1,
            ev ? event_kind_name(ev->kind) : "NONE",
            ev ? ev->addr : (uintptr_t)0);
    fflush(mc.trace_out_fp);
  }
  if (mc.verbose) {
    fprintf(stderr, "[ocaml_mc] step=%" PRIu64 " dom=%d ev=%s addr=0x%" PRIxPTR " -> next=%d\n",
            mc.step_count,
            ev ? ev->dom_id : -1,
            ev ? event_kind_name(ev->kind) : "NONE",
            ev ? ev->addr : (uintptr_t)0,
            chosen_dom);
  }
}

static int collect_runnable_locked(int *out_ids)
{
  int n = 0;
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    if (mc.domains[i].state == MC_DOM_RUNNABLE) {
      out_ids[n++] = i;
    }
  }
  return n;
}

static void report_deadlock_locked(void)
{
  fprintf(stderr, "\n[ocaml_mc] DEADLOCK DETECTED at step %" PRIu64 "!\n",
          mc.step_count);
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    mc_dom_state_t st = mc.domains[i].state;
    if (st == MC_DOM_BLOCKED_MUTEX) {
      fprintf(stderr, "  Domain %d: BLOCKED on Mutex %p\n",
              i, mc.domains[i].wait_obj);
    } else if (st == MC_DOM_BLOCKED_COND) {
      fprintf(stderr, "  Domain %d: BLOCKED on Condition %p\n",
              i, mc.domains[i].wait_obj);
    } else if (st == MC_DOM_STARTING) {
      fprintf(stderr, "  Domain %d: STARTING\n", i);
    }
  }
  if (mc.trace_out_fp) {
    fprintf(mc.trace_out_fp, "# DEADLOCK at step %" PRIu64 "\n", mc.step_count);
    fflush(mc.trace_out_fp);
    fclose(mc.trace_out_fp);
    mc.trace_out_fp = NULL;
  }
  fflush(stderr);
  _exit(MC_EXIT_DEADLOCK);
}

/* Park the calling domain until mc.active_dom == self_id.
   MUST be called with mc.lock HELD and domain lock HELD (inside OCaml/C prim).
   Releases mc.lock and enters OCaml blocking section while waiting so STW GC
   can proceed cleanly via the backup thread. Returns with mc.lock HELD and
   domain lock re-acquired. */
static void park_until_active_locked(int self_id)
{
  while (mc.active_dom != self_id) {
    /* Release mc.lock before entering blocking section to avoid lock-order
       inversion with STW GC; re-acquire mc.lock after entering blocking section. */
    pthread_mutex_unlock(&mc.lock);
    caml_enter_blocking_section();
    pthread_mutex_lock(&mc.lock);
    while (mc.active_dom != self_id) {
      pthread_cond_wait(&mc.domains[self_id].cond, &mc.lock);
    }
    pthread_mutex_unlock(&mc.lock);
    caml_leave_blocking_section();
    pthread_mutex_lock(&mc.lock);
  }
}

/* Core scheduling decision point.
   Called with mc.lock HELD and domain lock HELD.
   If self_id is still MC_DOM_RUNNABLE, it may be re-selected or parked.
   If self_id is blocked (MC_DOM_BLOCKED_*), another domain MUST be selected. */
static void schedule_locked(int self_id, const caml_mc_event_t *ev)
{
  if (ev) {
    mc.strategy.on_event(mc.strategy.ctx, ev);
  }

  int runnable[MC_MAX_DOMAINS];
  int count = collect_runnable_locked(runnable);

  if (count == 0) {
    /* Check if any domain is still blocked */
    bool any_blocked = false;
    for (int i = 0; i <= mc.max_dom_seen; i++) {
      if (mc.domains[i].state == MC_DOM_BLOCKED_MUTEX ||
          mc.domains[i].state == MC_DOM_BLOCKED_COND) {
        any_blocked = true;
        break;
      }
    }
    if (any_blocked) {
      report_deadlock_locked();
    }
    return;
  }

  /* Fast-path: if only 1 runnable domain and it's us, and no other live
     domains exist, skip step increment and strategy overhead. */
  if (count == 1 && runnable[0] == self_id && mc.live_domains <= 1) {
    mc.active_dom = self_id;
    return;
  }

  mc.step_count++;
  if (mc.max_steps > 0 && mc.step_count > mc.max_steps) {
    fprintf(stderr, "[ocaml_mc] MAX STEPS (%" PRIu64 ") exceeded (possible livelock)\n",
            mc.max_steps);
    if (mc.trace_out_fp) {
      fflush(mc.trace_out_fp);
      fclose(mc.trace_out_fp);
      mc.trace_out_fp = NULL;
    }
    _exit(MC_EXIT_MAX_STEPS);
  }

  int next_dom;
  if (count == 1) {
    next_dom = runnable[0];
  } else {
    next_dom = mc.strategy.pick_next(mc.strategy.ctx, runnable, count,
                                     self_id, mc.step_count);
    record_choice_locked(next_dom, ev);
  }

  if (next_dom != self_id) {
    mc.active_dom = next_dom;
    pthread_cond_signal(&mc.domains[next_dom].cond);
    park_until_active_locked(self_id);
  } else {
    mc.active_dom = self_id;
  }
}

/* =========================================================================
 * Sync Object Table Helpers (called with mc.lock HELD)
 * ========================================================================= */

static mc_mutex_entry_t *get_or_create_mutex_locked(void *mut)
{
  for (int i = 0; i < mc.num_mutexes; i++) {
    if (mc.mutexes[i].key == mut) return &mc.mutexes[i];
  }
  for (int i = 0; i < mc.num_mutexes; i++) {
    if (mc.mutexes[i].key == NULL) {
      mc.mutexes[i].key = mut;
      mc.mutexes[i].owner = -1;
      memset(mc.mutexes[i].waiters, 0, sizeof(mc.mutexes[i].waiters));
      return &mc.mutexes[i];
    }
  }
  if (mc.num_mutexes >= MC_MAX_SYNC_OBJS) {
    fprintf(stderr, "[ocaml_mc] exceeded MC_MAX_SYNC_OBJS mutexes\n");
    _exit(1);
  }
  mc_mutex_entry_t *e = &mc.mutexes[mc.num_mutexes++];
  e->key = mut;
  e->owner = -1;
  memset(e->waiters, 0, sizeof(e->waiters));
  return e;
}

static mc_cond_entry_t *get_or_create_cond_locked(void *cond)
{
  for (int i = 0; i < mc.num_conds; i++) {
    if (mc.conds[i].key == cond) return &mc.conds[i];
  }
  for (int i = 0; i < mc.num_conds; i++) {
    if (mc.conds[i].key == NULL) {
      mc.conds[i].key = cond;
      memset(mc.conds[i].waiters, 0, sizeof(mc.conds[i].waiters));
      return &mc.conds[i];
    }
  }
  if (mc.num_conds >= MC_MAX_SYNC_OBJS) {
    fprintf(stderr, "[ocaml_mc] exceeded MC_MAX_SYNC_OBJS condvars\n");
    _exit(1);
  }
  mc_cond_entry_t *e = &mc.conds[mc.num_conds++];
  e->key = cond;
  memset(e->waiters, 0, sizeof(e->waiters));
  return e;
}

static void unlock_mutex_internal_locked(mc_mutex_entry_t *m)
{
  m->owner = -1;
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    if (m->waiters[i]) {
      m->waiters[i] = false;
      if (mc.domains[i].state == MC_DOM_BLOCKED_MUTEX) {
        mc.domains[i].state = MC_DOM_RUNNABLE;
        mc.domains[i].wait_obj = NULL;
      }
    }
  }
}

/* =========================================================================
 * Initialization & Shutdown
 * ========================================================================= */

static void parse_config(const char *env_str, char *strategy_name, size_t s_len)
{
  char buf[1024];
  strncpy(buf, env_str, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';

  char *saveptr = NULL;
  for (char *tok = strtok_r(buf, ",", &saveptr);
       tok != NULL;
       tok = strtok_r(NULL, ",", &saveptr)) {
    char *eq = strchr(tok, '=');
    if (!eq) {
      if (strcmp(tok, "full") == 0) caml_mc_full_mode = 1;
      else if (strcmp(tok, "sync") == 0) caml_mc_full_mode = 0;
      else if (strcmp(tok, "verbose") == 0) mc.verbose = 1;
      continue;
    }
    *eq = '\0';
    const char *k = tok;
    const char *v = eq + 1;
    if (strcmp(k, "strategy") == 0) {
      strncpy(strategy_name, v, s_len - 1);
      strategy_name[s_len - 1] = '\0';
    } else if (strcmp(k, "granularity") == 0) {
      if (strcmp(v, "full") == 0) caml_mc_full_mode = 1;
      else caml_mc_full_mode = 0;
    } else if (strcmp(k, "seed") == 0) {
      mc.seed = strtoull(v, NULL, 10);
    } else if (strcmp(k, "pct_depth") == 0) {
      mc.pct_depth = atoi(v);
    } else if (strcmp(k, "pct_steps") == 0) {
      mc.pct_steps = strtoull(v, NULL, 10);
    } else if (strcmp(k, "max_steps") == 0) {
      mc.max_steps = strtoull(v, NULL, 10);
    } else if (strcmp(k, "fair_prefix") == 0) {
      mc.fair_prefix = strtoull(v, NULL, 10);
    } else if (strcmp(k, "trace_out") == 0) {
      strncpy(mc.trace_out_path, v, sizeof(mc.trace_out_path) - 1);
    } else if (strcmp(k, "trace_in") == 0) {
      strncpy(mc.trace_in_path, v, sizeof(mc.trace_in_path) - 1);
    } else if (strcmp(k, "verbose") == 0) {
      mc.verbose = atoi(v);
    }
  }
}

void caml_mc_init(void)
{
  const char *env = getenv("OCAML_MC");
  if (env == NULL || env[0] == '\0' || strcmp(env, "0") == 0) {
    caml_mc_enabled = 0;
    caml_mc_full_mode = 0;
    return;
  }

  memset(&mc, 0, sizeof(mc));
  pthread_mutex_init(&mc.lock, NULL);
  pthread_cond_init(&mc.start_cond, NULL);
  for (int i = 0; i < MC_MAX_DOMAINS; i++) {
    pthread_cond_init(&mc.domains[i].cond, NULL);
  }

  mc.seed = 1;
  mc.pct_depth = 2;
  mc.pct_steps = 50;
  mc.max_steps = 1000000;
  mc.fair_prefix = 1000;
  char strategy_name[64] = "random";

  parse_config(env, strategy_name, sizeof(strategy_name));

  if (mc.trace_out_path[0] != '\0') {
    mc.trace_out_fp = fopen(mc.trace_out_path, "w");
    if (!mc.trace_out_fp) {
      fprintf(stderr, "[ocaml_mc] failed to open trace_out '%s': %s\n",
              mc.trace_out_path, strerror(errno));
      exit(1);
    }
    fprintf(mc.trace_out_fp, "# strategy=%s granularity=%s seed=%" PRIu64 "\n",
            strategy_name, caml_mc_full_mode ? "full" : "sync", mc.seed);
  }

  if (strcmp(strategy_name, "random") == 0) {
    mc.strategy.name = "random";
    mc.strategy.ctx = calloc(1, sizeof(strat_random_ctx_t));
    mc.strategy.init = strat_random_init;
    mc.strategy.destroy = strat_noop_destroy;
    mc.strategy.on_spawn = strat_noop_spawn;
    mc.strategy.on_exit = strat_noop_exit;
    mc.strategy.on_event = strat_noop_event;
    mc.strategy.pick_next = strat_random_pick;
  } else if (strcmp(strategy_name, "pct") == 0 ||
             strcmp(strategy_name, "fair-pct") == 0) {
    strat_pct_ctx_t *pctx = (strat_pct_ctx_t *)calloc(1, sizeof(strat_pct_ctx_t));
    pctx->fair = (strcmp(strategy_name, "fair-pct") == 0);
    mc.strategy.name = pctx->fair ? "fair-pct" : "pct";
    mc.strategy.ctx = pctx;
    mc.strategy.init = strat_pct_init;
    mc.strategy.destroy = strat_noop_destroy;
    mc.strategy.on_spawn = strat_pct_on_spawn;
    mc.strategy.on_exit = strat_noop_exit;
    mc.strategy.on_event = strat_noop_event;
    mc.strategy.pick_next = strat_pct_pick;
  } else if (strcmp(strategy_name, "replay") == 0) {
    mc.strategy.name = "replay";
    mc.strategy.ctx = calloc(1, sizeof(strat_replay_ctx_t));
    mc.strategy.init = strat_replay_init;
    mc.strategy.destroy = strat_replay_destroy;
    mc.strategy.on_spawn = strat_noop_spawn;
    mc.strategy.on_exit = strat_noop_exit;
    mc.strategy.on_event = strat_noop_event;
    mc.strategy.pick_next = strat_replay_pick;
  } else {
    fprintf(stderr, "[ocaml_mc] unknown strategy '%s'\n", strategy_name);
    exit(1);
  }

  mc.strategy.init(mc.strategy.ctx, mc.seed, mc.pct_depth, mc.pct_steps,
                   mc.fair_prefix, mc.trace_in_path);

  /* Register main domain (unique_id 0) as active */
  mc.domains[0].state = MC_DOM_RUNNABLE;
  mc.domains[0].ready = true;
  mc.max_dom_seen = 0;
  mc.active_dom = 0;
  mc.live_domains = 1;

  caml_mc_enabled = 1;

  if (mc.verbose) {
    fprintf(stderr,
            "[ocaml_mc] initialized: strategy=%s granularity=%s seed=%" PRIu64 "\n",
            mc.strategy.name, caml_mc_full_mode ? "full" : "sync", mc.seed);
  }
}

void caml_mc_shutdown(void)
{
  if (!caml_mc_enabled) return;
  pthread_mutex_lock(&mc.lock);
  if (mc.trace_out_fp) {
    fprintf(mc.trace_out_fp, "# COMPLETED steps=%" PRIu64 "\n", mc.step_count);
    fflush(mc.trace_out_fp);
    fclose(mc.trace_out_fp);
    mc.trace_out_fp = NULL;
  }
  if (mc.strategy.destroy && mc.strategy.ctx) {
    mc.strategy.destroy(mc.strategy.ctx);
    mc.strategy.ctx = NULL;
  }
  caml_mc_enabled = 0;
  caml_mc_full_mode = 0;
  pthread_mutex_unlock(&mc.lock);
}

/* =========================================================================
 * Domain Lifecycle Hooks
 * ========================================================================= */

void caml_mc_domain_spawn(int child_unique_id)
{
  if (!caml_mc_enabled) return;
  if (child_unique_id < 0 || child_unique_id >= MC_MAX_DOMAINS) {
    fprintf(stderr, "[ocaml_mc] exceeded MC_MAX_DOMAINS (%d)\n", MC_MAX_DOMAINS);
    _exit(1);
  }

  int self_id = current_dom_id();

  pthread_mutex_lock(&mc.lock);
  if (child_unique_id > mc.max_dom_seen) mc.max_dom_seen = child_unique_id;
  if (mc.domains[child_unique_id].state == MC_DOM_UNUSED) {
    mc.domains[child_unique_id].state = MC_DOM_STARTING;
  }

  /* Wait until the child domain has installed its backup thread and reached
     caml_mc_domain_start(). Release domain lock while waiting for STW safety. */
  while (!mc.domains[child_unique_id].ready) {
    pthread_mutex_unlock(&mc.lock);
    caml_enter_blocking_section();
    pthread_mutex_lock(&mc.lock);
    while (!mc.domains[child_unique_id].ready) {
      pthread_cond_wait(&mc.start_cond, &mc.lock);
    }
    pthread_mutex_unlock(&mc.lock);
    caml_leave_blocking_section();
    pthread_mutex_lock(&mc.lock);
  }

  mc.strategy.on_spawn(mc.strategy.ctx, self_id, child_unique_id);

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_DOMAIN_SPAWN,
    .addr = (uintptr_t)child_unique_id,
    .is_write = false,
    .is_atomic = false
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
}

void caml_mc_domain_start(int unique_id)
{
  if (!caml_mc_enabled) return;
  if (unique_id < 0 || unique_id >= MC_MAX_DOMAINS) {
    fprintf(stderr, "[ocaml_mc] exceeded MC_MAX_DOMAINS (%d)\n", MC_MAX_DOMAINS);
    _exit(1);
  }

  pthread_mutex_lock(&mc.lock);
  if (unique_id > mc.max_dom_seen) mc.max_dom_seen = unique_id;
  mc.domains[unique_id].state = MC_DOM_RUNNABLE;
  mc.domains[unique_id].ready = true;
  mc.live_domains++;
  pthread_cond_broadcast(&mc.start_cond);

  /* Park until the scheduler grants us the active-domain token. */
  park_until_active_locked(unique_id);
  pthread_mutex_unlock(&mc.lock);
}

void caml_mc_domain_exit(int unique_id)
{
  if (!caml_mc_enabled) return;

  pthread_mutex_lock(&mc.lock);
  mc.domains[unique_id].state = MC_DOM_TERMINATED;
  mc.domains[unique_id].wait_obj = NULL;
  mc.live_domains--;
  mc.strategy.on_exit(mc.strategy.ctx, unique_id);

  caml_mc_event_t ev = {
    .dom_id = unique_id,
    .kind = MC_EV_DOMAIN_EXIT,
    .addr = (uintptr_t)unique_id,
    .is_write = false,
    .is_atomic = false
  };
  mc.strategy.on_event(mc.strategy.ctx, &ev);

  int runnable[MC_MAX_DOMAINS];
  int count = collect_runnable_locked(runnable);
  if (count > 0) {
    mc.step_count++;
    int next_dom;
    if (count == 1) {
      next_dom = runnable[0];
    } else {
      next_dom = mc.strategy.pick_next(mc.strategy.ctx, runnable, count,
                                       unique_id, mc.step_count);
      record_choice_locked(next_dom, &ev);
    }
    mc.active_dom = next_dom;
    pthread_cond_signal(&mc.domains[next_dom].cond);
  } else {
    bool any_blocked = false;
    for (int i = 0; i <= mc.max_dom_seen; i++) {
      if (mc.domains[i].state == MC_DOM_BLOCKED_MUTEX ||
          mc.domains[i].state == MC_DOM_BLOCKED_COND) {
        any_blocked = true;
        break;
      }
    }
    if (any_blocked) {
      report_deadlock_locked();
    }
    mc.active_dom = -1;
  }
  pthread_mutex_unlock(&mc.lock);
}

void caml_mc_cpu_relax(void)
{
  if (!caml_mc_enabled) return;
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);
  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_YIELD,
    .addr = 0,
    .is_write = false,
    .is_atomic = false
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
}

/* =========================================================================
 * Memory & Atomic Hooks
 * ========================================================================= */

void caml_mc_before_atomic(caml_mc_event_kind_t kind, uintptr_t addr,
                           bool is_write)
{
  if (!caml_mc_enabled) return;
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);
  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = kind,
    .addr = addr,
    .is_write = is_write,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
}

void caml_mc_mem_access(uintptr_t addr, bool is_write)
{
  if (!caml_mc_full_mode) return;
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);
  if (mc.live_domains <= 1) {
    pthread_mutex_unlock(&mc.lock);
    return;
  }
  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = is_write ? MC_EV_WRITE : MC_EV_READ,
    .addr = addr,
    .is_write = is_write,
    .is_atomic = false
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
}

/* =========================================================================
 * Virtualized Mutex & Condition Hooks
 * ========================================================================= */

int caml_mc_mutex_lock(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_LOCK,
    .addr = (uintptr_t)mut,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);

  for (;;) {
    mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
    if (m->owner == -1) {
      m->owner = self_id;
      pthread_mutex_unlock(&mc.lock);
      return 0;
    }
    if (m->owner == self_id) {
      pthread_mutex_unlock(&mc.lock);
      return EDEADLK;
    }
    /* Block on mutex */
    m->waiters[self_id] = true;
    mc.domains[self_id].state = MC_DOM_BLOCKED_MUTEX;
    mc.domains[self_id].wait_obj = mut;
    schedule_locked(self_id, NULL);
    /* When woken, loop to re-check mutex ownership */
  }
}

int caml_mc_mutex_try_lock(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_TRY_LOCK,
    .addr = (uintptr_t)mut,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);

  mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
  int ret;
  if (m->owner == -1) {
    m->owner = self_id;
    ret = 0;
  } else {
    ret = EBUSY;
  }
  pthread_mutex_unlock(&mc.lock);
  return ret;
}

int caml_mc_mutex_unlock_no_yield(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);
  mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
  if (m->owner != self_id) {
    pthread_mutex_unlock(&mc.lock);
    return EPERM;
  }
  unlock_mutex_internal_locked(m);
  pthread_mutex_unlock(&mc.lock);
  return 0;
}

int caml_mc_mutex_unlock(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);
  mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
  if (m->owner != self_id) {
    pthread_mutex_unlock(&mc.lock);
    return EPERM;
  }
  unlock_mutex_internal_locked(m);

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_UNLOCK,
    .addr = (uintptr_t)mut,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
  return 0;
}

void caml_mc_mutex_destroy(void *mut)
{
  if (!caml_mc_enabled) return;
  pthread_mutex_lock(&mc.lock);
  for (int i = 0; i < mc.num_mutexes; i++) {
    if (mc.mutexes[i].key == mut) {
      mc.mutexes[i].key = NULL;
      mc.mutexes[i].owner = -1;
      memset(mc.mutexes[i].waiters, 0, sizeof(mc.mutexes[i].waiters));
      break;
    }
  }
  pthread_mutex_unlock(&mc.lock);
}

int caml_mc_cond_wait(void *cond, void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
  if (m->owner != self_id) {
    pthread_mutex_unlock(&mc.lock);
    return EPERM;
  }

  /* Atomically release mutex and block on condvar */
  unlock_mutex_internal_locked(m);
  mc_cond_entry_t *c = get_or_create_cond_locked(cond);
  c->waiters[self_id] = true;
  mc.domains[self_id].state = MC_DOM_BLOCKED_COND;
  mc.domains[self_id].wait_obj = cond;

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_COND_WAIT,
    .addr = (uintptr_t)cond,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);

  /* Woken up from condvar: re-acquire mutex before returning */
  for (;;) {
    m = get_or_create_mutex_locked(mut);
    if (m->owner == -1) {
      m->owner = self_id;
      pthread_mutex_unlock(&mc.lock);
      return 0;
    }
    m->waiters[self_id] = true;
    mc.domains[self_id].state = MC_DOM_BLOCKED_MUTEX;
    mc.domains[self_id].wait_obj = mut;
    schedule_locked(self_id, NULL);
  }
}

int caml_mc_cond_signal(void *cond)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  mc_cond_entry_t *c = get_or_create_cond_locked(cond);
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    if (c->waiters[i]) {
      c->waiters[i] = false;
      if (mc.domains[i].state == MC_DOM_BLOCKED_COND) {
        mc.domains[i].state = MC_DOM_RUNNABLE;
        mc.domains[i].wait_obj = NULL;
      }
      break;
    }
  }

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_COND_SIGNAL,
    .addr = (uintptr_t)cond,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
  return 0;
}

int caml_mc_cond_broadcast_no_yield(void *cond)
{
  pthread_mutex_lock(&mc.lock);
  mc_cond_entry_t *c = get_or_create_cond_locked(cond);
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    if (c->waiters[i]) {
      c->waiters[i] = false;
      if (mc.domains[i].state == MC_DOM_BLOCKED_COND) {
        mc.domains[i].state = MC_DOM_RUNNABLE;
        mc.domains[i].wait_obj = NULL;
      }
    }
  }
  pthread_mutex_unlock(&mc.lock);
  return 0;
}

int caml_mc_cond_broadcast(void *cond)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  mc_cond_entry_t *c = get_or_create_cond_locked(cond);
  for (int i = 0; i <= mc.max_dom_seen; i++) {
    if (c->waiters[i]) {
      c->waiters[i] = false;
      if (mc.domains[i].state == MC_DOM_BLOCKED_COND) {
        mc.domains[i].state = MC_DOM_RUNNABLE;
        mc.domains[i].wait_obj = NULL;
      }
    }
  }

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_COND_BROADCAST,
    .addr = (uintptr_t)cond,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
  return 0;
}

void caml_mc_cond_destroy(void *cond)
{
  if (!caml_mc_enabled) return;
  pthread_mutex_lock(&mc.lock);
  for (int i = 0; i < mc.num_conds; i++) {
    if (mc.conds[i].key == cond) {
      mc.conds[i].key = NULL;
      memset(mc.conds[i].waiters, 0, sizeof(mc.conds[i].waiters));
      break;
    }
  }
  pthread_mutex_unlock(&mc.lock);
}
