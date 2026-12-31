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
#include <sys/wait.h>
#include <unistd.h>

#include "caml/domain.h"
#include "caml/domain_state.h"
#include "caml/interp.h"
#include "caml/mc.h"
#include "caml/printexc.h"
#include "caml/signals.h"

#include "mc/mc_internal.h"
#include "mc/mc_strategies.c"
#include "mc/mc_trust.c"

/* =========================================================================
 * Global fast-path flags
 * ========================================================================= */

int caml_mc_enabled = 0;
int caml_mc_full_mode = 0;

/* =========================================================================
 * Internal Data Structures
 * ========================================================================= */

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
  uint64_t loc_id;
  int owner; /* -1 if unlocked */
  bool waiters[MC_MAX_DOMAINS];
} mc_mutex_entry_t;

typedef struct {
  void *key;
  uint64_t loc_id;
  bool waiters[MC_MAX_DOMAINS];
} mc_cond_entry_t;

/* IPC messages between forked worker and coordinator parent */
typedef struct {
  bool has_event;
  bool need_choice;
  caml_mc_event_t ev;
  int current_dom;
  uint64_t step;
  int runnable_count;
  int runnable_ids[MC_MAX_DOMAINS];
} mc_ipc_req_t;

typedef struct {
  caml_mc_choice_t choice;
} mc_ipc_resp_t;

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
  uint32_t dom_sync_seq[MC_MAX_DOMAINS];

  uint64_t step_count;
  caml_mc_config_t cfg;
  char strategy_name[64];
  char graph_dir_path[512];
  char trace_out_path[512];
  char trace_in_path[512];
  FILE *trace_out_fp;

  /* Worker-mode IPC descriptors (when forked from caml_mc_run_loop) */
  bool is_worker;
  int req_fd;
  int resp_fd;

  caml_mc_strategy_t strategy;
} mc;

/* =========================================================================
 * Helpers & Pipe I/O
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

static bool write_all(int fd, const void *buf, size_t len)
{
  const char *p = (const char *)buf;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    p += n;
    len -= (size_t)n;
  }
  return true;
}

static bool read_all(int fd, void *buf, size_t len)
{
  char *p = (char *)buf;
  while (len > 0) {
    ssize_t n = read(fd, p, len);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    p += n;
    len -= (size_t)n;
  }
  return true;
}

static int current_dom_id(void)
{
  return Caml_state->unique_id;
}

static void record_choice(FILE *fp, uint64_t step, int chosen_dom,
                          const caml_mc_event_t *ev)
{
  if (fp) {
    fprintf(fp, "%d # step=%" PRIu64 " from=%d ev=%s addr=0x%" PRIxPTR "\n",
            chosen_dom, step,
            ev ? ev->dom_id : -1,
            ev ? event_kind_name(ev->kind) : "NONE",
            ev ? ev->addr : (uintptr_t)0);
    fflush(fp);
  }
  if (mc.cfg.verbose) {
    fprintf(stderr, "[ocaml_mc] step=%" PRIu64 " dom=%d ev=%s addr=0x%" PRIxPTR " -> next=%d\n",
            step,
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
  _exit(CAML_MC_EXIT_DEADLOCK);
}

/* Park the calling domain until mc.active_dom == self_id.
   MUST be called with mc.lock HELD and domain lock HELD. */
static void park_until_active_locked(int self_id)
{
  while (mc.active_dom != self_id) {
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

/* Consult strategy (locally in single-run mode, or via IPC to parent in
   multi-run worker mode). Called with mc.lock HELD. */
static caml_mc_choice_t consult_strategy_locked(const caml_mc_event_t *ev,
                                                const int *runnable,
                                                int count,
                                                int self_id,
                                                uint64_t step,
                                                bool need_choice)
{
  if (mc.is_worker) {
    mc_ipc_req_t req;
    memset(&req, 0, sizeof(req));
    req.has_event = (ev != NULL);
    req.need_choice = need_choice;
    if (ev) req.ev = *ev;
    req.current_dom = self_id;
    req.step = step;
    req.runnable_count = count;
    if (count > 0 && runnable) {
      memcpy(req.runnable_ids, runnable, (size_t)count * sizeof(int));
    }
    if (!write_all(mc.req_fd, &req, sizeof(req))) {
      _exit(CAML_MC_EXIT_HALTED);
    }
    mc_ipc_resp_t resp;
    if (!read_all(mc.resp_fd, &resp, sizeof(resp))) {
      _exit(CAML_MC_EXIT_HALTED);
    }
    return resp.choice;
  }

  caml_mc_action_t act = MC_ACTION_CONTINUE;
  if (ev) {
    act = mc.strategy.update_event(mc.strategy.state, ev);
    if (act == MC_ACTION_HALT_EXECUTION) {
      caml_mc_choice_t c = mc_make_choice(-1);
      c.action = MC_ACTION_HALT_EXECUTION;
      return c;
    }
  }
  if (!need_choice) {
    return mc_make_choice(count > 0 ? runnable[0] : -1);
  }
  caml_mc_choice_t c = mc.strategy.next_task(mc.strategy.state, runnable, count,
                                             self_id, step);
  if (c.action == MC_ACTION_CONTINUE) {
    record_choice(mc.trace_out_fp, step, c.next_dom, ev);
  }
  return c;
}

/* Schedule BEFORE executing an event (reads, writes, atomics, mutex lock).
   1. Ask strategy which runnable domain runs next; park if not self_id.
   2. Once self_id holds the active token, notify strategy of [ev] right
      before the actual operation executes, so event order matches real
      SC memory execution order 1-to-1. */
static void schedule_before_op_locked(int self_id, const caml_mc_event_t *ev)
{
  int runnable[MC_MAX_DOMAINS];
  int count = collect_runnable_locked(runnable);

  if (count == 0) return;

  if (count == 1 && runnable[0] == self_id && mc.live_domains <= 1) {
    mc.active_dom = self_id;
    return;
  }

  mc.step_count++;
  if (mc.cfg.max_steps > 0 && mc.step_count > mc.cfg.max_steps) {
    fprintf(stderr, "[ocaml_mc] MAX STEPS (%" PRIu64 ") exceeded (possible livelock)\n",
            mc.cfg.max_steps);
    if (mc.trace_out_fp) {
      fflush(mc.trace_out_fp);
      fclose(mc.trace_out_fp);
      mc.trace_out_fp = NULL;
    }
    _exit(CAML_MC_EXIT_MAX_STEPS);
  }

  /* Step 1: Pick next runnable domain BEFORE executing ev */
  bool need_choice = (count > 1);
  if (need_choice) {
    caml_mc_choice_t c = consult_strategy_locked(NULL, runnable, count,
                                                 self_id, mc.step_count, true);
    if (c.action == MC_ACTION_HALT_EXECUTION) {
      _exit(CAML_MC_EXIT_HALTED);
    }
    int next_dom = c.next_dom;
    if (next_dom != self_id) {
      mc.active_dom = next_dom;
      pthread_cond_signal(&mc.domains[next_dom].cond);
      park_until_active_locked(self_id);
    } else {
      mc.active_dom = self_id;
    }
  } else {
    mc.active_dom = self_id;
  }

  /* Step 2: Now self_id is active and about to execute ev; report ev! */
  if (ev) {
    caml_mc_choice_t c = consult_strategy_locked(ev, NULL, 0,
                                                 self_id, mc.step_count, false);
    if (c.action == MC_ACTION_HALT_EXECUTION) {
      _exit(CAML_MC_EXIT_HALTED);
    }
  }
}

/* Schedule AFTER an event has already taken effect (spawn, unlock, signal,
   broadcast, cond_wait, blocking on mutex). */
static void schedule_locked(int self_id, const caml_mc_event_t *ev)
{
  int runnable[MC_MAX_DOMAINS];
  int count = collect_runnable_locked(runnable);

  if (count == 0) {
    if (ev) {
      (void)consult_strategy_locked(ev, NULL, 0, self_id, mc.step_count, false);
    }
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
     domains exist, skip strategy/IPC overhead (except on DOMAIN_SPAWN). */
  if (count == 1 && runnable[0] == self_id && mc.live_domains <= 1 &&
      (!ev || ev->kind != MC_EV_DOMAIN_SPAWN)) {
    mc.active_dom = self_id;
    return;
  }

  mc.step_count++;
  if (mc.cfg.max_steps > 0 && mc.step_count > mc.cfg.max_steps) {
    fprintf(stderr, "[ocaml_mc] MAX STEPS (%" PRIu64 ") exceeded (possible livelock)\n",
            mc.cfg.max_steps);
    if (mc.trace_out_fp) {
      fflush(mc.trace_out_fp);
      fclose(mc.trace_out_fp);
      mc.trace_out_fp = NULL;
    }
    _exit(CAML_MC_EXIT_MAX_STEPS);
  }

  bool need_choice = (count > 1);
  caml_mc_choice_t c = consult_strategy_locked(ev, runnable, count,
                                               self_id, mc.step_count,
                                               need_choice);
  if (c.action == MC_ACTION_HALT_EXECUTION) {
    _exit(CAML_MC_EXIT_HALTED);
  }

  int next_dom = need_choice ? c.next_dom : runnable[0];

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

static uint64_t next_sync_loc_id_locked(int creator_dom, uint64_t tag)
{
  uint32_t seq = 0;
  if (creator_dom >= 0 && creator_dom < MC_MAX_DOMAINS) {
    seq = ++mc.dom_sync_seq[creator_dom];
  }
  return tag | ((uint64_t)(creator_dom & 0xFFFF) << 32) | (uint64_t)seq;
}

static mc_mutex_entry_t *get_or_create_mutex_locked(void *mut)
{
  for (int i = 0; i < mc.num_mutexes; i++) {
    if (mc.mutexes[i].key == mut) return &mc.mutexes[i];
  }
  int creator = current_dom_id();
  for (int i = 0; i < mc.num_mutexes; i++) {
    if (mc.mutexes[i].key == NULL) {
      mc.mutexes[i].key = mut;
      mc.mutexes[i].loc_id = next_sync_loc_id_locked(creator, UINT64_C(0x8000000000000000));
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
  e->loc_id = next_sync_loc_id_locked(creator, UINT64_C(0x8000000000000000));
  e->owner = -1;
  memset(e->waiters, 0, sizeof(e->waiters));
  return e;
}

static mc_cond_entry_t *get_or_create_cond_locked(void *cond)
{
  for (int i = 0; i < mc.num_conds; i++) {
    if (mc.conds[i].key == cond) return &mc.conds[i];
  }
  int creator = current_dom_id();
  for (int i = 0; i < mc.num_conds; i++) {
    if (mc.conds[i].key == NULL) {
      mc.conds[i].key = cond;
      mc.conds[i].loc_id = next_sync_loc_id_locked(creator, UINT64_C(0x9000000000000000));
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
  e->loc_id = next_sync_loc_id_locked(creator, UINT64_C(0x9000000000000000));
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
 * Initialization, Multi-Iteration Loop, & Shutdown
 * ========================================================================= */

static void parse_config(const char *env_str)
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
      if (strcmp(tok, "full") == 0) {
        caml_mc_full_mode = 1;
        mc.cfg.full_mode = 1;
      } else if (strcmp(tok, "sync") == 0) {
        caml_mc_full_mode = 0;
        mc.cfg.full_mode = 0;
      } else if (strcmp(tok, "verbose") == 0) {
        mc.cfg.verbose = 1;
      } else if (strcmp(tok, "debug") == 0) {
        mc.cfg.debug = 1;
      }
      continue;
    }
    *eq = '\0';
    const char *k = tok;
    const char *v = eq + 1;
    if (strcmp(k, "strategy") == 0) {
      strncpy(mc.strategy_name, v, sizeof(mc.strategy_name) - 1);
      mc.strategy_name[sizeof(mc.strategy_name) - 1] = '\0';
    } else if (strcmp(k, "granularity") == 0) {
      mc.cfg.full_mode = (strcmp(v, "full") == 0) ? 1 : 0;
      caml_mc_full_mode = mc.cfg.full_mode;
    } else if (strcmp(k, "iterations") == 0) {
      mc.cfg.iterations = strtoull(v, NULL, 10);
    } else if (strcmp(k, "seed") == 0) {
      mc.cfg.seed = strtoull(v, NULL, 10);
    } else if (strcmp(k, "pct_depth") == 0) {
      mc.cfg.pct_depth = atoi(v);
    } else if (strcmp(k, "pct_steps") == 0) {
      mc.cfg.pct_steps = strtoull(v, NULL, 10);
    } else if (strcmp(k, "max_steps") == 0) {
      mc.cfg.max_steps = strtoull(v, NULL, 10);
    } else if (strcmp(k, "fair_prefix") == 0) {
      mc.cfg.fair_prefix = strtoull(v, NULL, 10);
    } else if (strcmp(k, "trace_out") == 0) {
      strncpy(mc.trace_out_path, v, sizeof(mc.trace_out_path) - 1);
    } else if (strcmp(k, "trace_in") == 0) {
      strncpy(mc.trace_in_path, v, sizeof(mc.trace_in_path) - 1);
    } else if (strcmp(k, "graph_dir") == 0) {
      strncpy(mc.graph_dir_path, v, sizeof(mc.graph_dir_path) - 1);
      mc.cfg.debug = 1;
    } else if (strcmp(k, "debug") == 0) {
      mc.cfg.debug = atoi(v);
    } else if (strcmp(k, "verbose") == 0) {
      mc.cfg.verbose = atoi(v);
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

  mc.cfg.iterations = 1;
  mc.cfg.seed = 1;
  mc.cfg.pct_depth = 2;
  mc.cfg.pct_steps = 50;
  mc.cfg.max_steps = 1000000;
  mc.cfg.fair_prefix = 1000;
  strcpy(mc.strategy_name, "random");

  parse_config(env);
  if (mc.cfg.debug && mc.graph_dir_path[0] == '\0') {
    strncpy(mc.graph_dir_path, "/tmp/ocamlmc_graphs",
            sizeof(mc.graph_dir_path) - 1);
  }
  mc.cfg.graph_dir = mc.graph_dir_path;
  mc.cfg.trace_in = mc.trace_in_path;
  mc.cfg.trace_out = mc.trace_out_path;

  if (strcmp(mc.strategy_name, "random") == 0) {
    caml_mc_random_setup(&mc.strategy);
  } else if (strcmp(mc.strategy_name, "pct") == 0) {
    caml_mc_pct_setup(&mc.strategy, false);
  } else if (strcmp(mc.strategy_name, "fair-pct") == 0) {
    caml_mc_pct_setup(&mc.strategy, true);
  } else if (strcmp(mc.strategy_name, "replay") == 0) {
    caml_mc_replay_setup(&mc.strategy);
    mc.cfg.iterations = 1;
  } else if (strcmp(mc.strategy_name, "trust") == 0) {
    caml_mc_trust_setup(&mc.strategy);
  } else {
    fprintf(stderr, "[ocaml_mc] unknown strategy '%s'\n", mc.strategy_name);
    exit(1);
  }

  mc.strategy.init(mc.strategy.state, &mc.cfg);

  /* Register main domain (unique_id 0) as active */
  mc.domains[0].state = MC_DOM_RUNNABLE;
  mc.domains[0].ready = true;
  mc.max_dom_seen = 0;
  mc.active_dom = 0;
  mc.live_domains = 1;
  mc.is_worker = false;
  mc.req_fd = -1;
  mc.resp_fd = -1;

  caml_mc_enabled = 1;

  if (!caml_mc_is_multi_run()) {
    mc.strategy.init_iteration(mc.strategy.state, 1);
    if (mc.trace_out_path[0] != '\0') {
      mc.trace_out_fp = fopen(mc.trace_out_path, "w");
      if (!mc.trace_out_fp) {
        fprintf(stderr, "[ocaml_mc] failed to open trace_out '%s': %s\n",
                mc.trace_out_path, strerror(errno));
        exit(1);
      }
      fprintf(mc.trace_out_fp, "# strategy=%s granularity=%s seed=%" PRIu64 "\n",
              mc.strategy.name, caml_mc_full_mode ? "full" : "sync", mc.cfg.seed);
    }
  }

  if (mc.cfg.verbose) {
    fprintf(stderr,
            "[ocaml_mc] initialized: strategy=%s granularity=%s iterations=%" PRIu64 " seed=%" PRIu64 "\n",
            mc.strategy.name, caml_mc_full_mode ? "full" : "sync",
            mc.cfg.iterations, mc.cfg.seed);
  }
}

bool caml_mc_is_multi_run(void)
{
  return caml_mc_enabled &&
         (mc.cfg.iterations > 1 || strcmp(mc.strategy_name, "trust") == 0);
}

int caml_mc_run_loop(code_t start_code, asize_t code_size)
{
  uint64_t iter = 0;
  while (mc.strategy.has_next_iteration(mc.strategy.state, iter + 1)) {
    iter++;
    mc.strategy.init_iteration(mc.strategy.state, iter);

    FILE *iter_trace_fp = NULL;
    if (mc.trace_out_path[0] != '\0') {
      iter_trace_fp = fopen(mc.trace_out_path, "w");
      if (iter_trace_fp) {
        fprintf(iter_trace_fp,
                "# strategy=%s granularity=%s iter=%" PRIu64 " base_seed=%" PRIu64 "\n",
                mc.strategy.name, caml_mc_full_mode ? "full" : "sync",
                iter, mc.cfg.seed);
      }
    }

    int req_pipe[2], resp_pipe[2];
    if (pipe(req_pipe) != 0 || pipe(resp_pipe) != 0) {
      perror("[ocaml_mc] pipe");
      if (iter_trace_fp) fclose(iter_trace_fp);
      return 1;
    }

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
      perror("[ocaml_mc] fork");
      if (iter_trace_fp) fclose(iter_trace_fp);
      return 1;
    }

    if (pid == 0) {
      /* Child worker process: reinitialize OCaml's domain lock after fork */
      caml_atfork_hook();
      close(req_pipe[0]);
      close(resp_pipe[1]);
      if (iter_trace_fp) fclose(iter_trace_fp);
      mc.is_worker = true;
      mc.req_fd = req_pipe[1];
      mc.resp_fd = resp_pipe[0];
      mc.trace_out_fp = NULL;

      value res = caml_interprete(start_code, code_size);
      if (Is_exception_result(res)) {
        value exn = Extract_exception(res);
        caml_fatal_uncaught_exception(exn);
      }
      fflush(stdout);
      fflush(stderr);
      _exit(0);
    }

    /* Coordinator parent process */
    close(req_pipe[1]);
    close(resp_pipe[0]);

    mc_ipc_req_t req;
    while (read_all(req_pipe[0], &req, sizeof(req))) {
      mc_ipc_resp_t resp;
      caml_mc_action_t act = MC_ACTION_CONTINUE;
      if (req.has_event) {
        act = mc.strategy.update_event(mc.strategy.state, &req.ev);
      }
      if (act == MC_ACTION_HALT_EXECUTION) {
        resp.choice = mc_make_choice(-1);
        resp.choice.action = MC_ACTION_HALT_EXECUTION;
      } else if (req.need_choice) {
        resp.choice = mc.strategy.next_task(mc.strategy.state,
                                            req.runnable_ids,
                                            req.runnable_count,
                                            req.current_dom,
                                            req.step);
        if (resp.choice.action == MC_ACTION_CONTINUE) {
          record_choice(iter_trace_fp, req.step, resp.choice.next_dom,
                        req.has_event ? &req.ev : NULL);
        }
      } else {
        resp.choice = mc_make_choice(req.runnable_count > 0 ? req.runnable_ids[0] : -1);
      }
      if (!write_all(resp_pipe[1], &resp, sizeof(resp))) {
        break;
      }
    }

    close(req_pipe[0]);
    close(resp_pipe[1]);

    int status = 0;
    waitpid(pid, &status, 0);
    int exit_code = 1;
    if (WIFEXITED(status)) {
      exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
      exit_code = 128 + WTERMSIG(status);
    }

    if (iter_trace_fp) {
      fprintf(iter_trace_fp, "# EXIT code=%d iter=%" PRIu64 "\n", exit_code, iter);
      fflush(iter_trace_fp);
      fclose(iter_trace_fp);
    }

    mc.strategy.teardown_iteration(mc.strategy.state, iter, exit_code);

    if (exit_code != 0 && exit_code != CAML_MC_EXIT_HALTED) {
      const char *kind = "FAILURE";
      if (exit_code == CAML_MC_EXIT_DEADLOCK) kind = "DEADLOCK";
      else if (exit_code == CAML_MC_EXIT_MAX_STEPS) kind = "MAX_STEPS / LIVELOCK";
      fprintf(stderr,
              "[ocaml_mc] BUG FOUND on iteration %" PRIu64 "/%" PRIu64 ": %s (exit code %d)\n",
              iter, mc.cfg.iterations, kind, exit_code);
      if (mc.trace_out_path[0] != '\0') {
        fprintf(stderr, "[ocaml_mc] Trace saved to: %s\n", mc.trace_out_path);
      }
      return exit_code;
    }
  }

  printf("[ocaml_mc] PASS: %" PRIu64 " iterations completed without error.\n", iter);
  return 0;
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
  if (!mc.is_worker && mc.strategy.teardown && mc.strategy.state) {
    mc.strategy.teardown(mc.strategy.state);
    mc.strategy.state = NULL;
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

  caml_mc_event_t ev = {
    .dom_id = unique_id,
    .kind = MC_EV_DOMAIN_EXIT,
    .addr = (uintptr_t)unique_id,
    .is_write = false,
    .is_atomic = false
  };

  int runnable[MC_MAX_DOMAINS];
  int count = collect_runnable_locked(runnable);
  if (count > 0) {
    mc.step_count++;
    bool need_choice = (count > 1);
    caml_mc_choice_t c = consult_strategy_locked(&ev, runnable, count,
                                                 unique_id, mc.step_count,
                                                 need_choice);
    if (c.action == MC_ACTION_HALT_EXECUTION) {
      _exit(CAML_MC_EXIT_HALTED);
    }
    int next_dom = need_choice ? c.next_dom : runnable[0];
    mc.active_dom = next_dom;
    pthread_cond_signal(&mc.domains[next_dom].cond);
  } else {
    (void)consult_strategy_locked(&ev, NULL, 0, unique_id, mc.step_count, false);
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
  schedule_before_op_locked(self_id, &ev);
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
  schedule_before_op_locked(self_id, &ev);
  pthread_mutex_unlock(&mc.lock);
}

/* =========================================================================
 * Virtualized Mutex & Condition Hooks
 * ========================================================================= */

int caml_mc_mutex_lock(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  /* Yield before attempting to acquire mutex */
  schedule_before_op_locked(self_id, NULL);

  for (;;) {
    mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
    if (m->owner == -1) {
      m->owner = self_id;
      caml_mc_event_t ev = {
        .dom_id = self_id,
        .kind = MC_EV_MUTEX_LOCK,
        .addr = (uintptr_t)m->loc_id,
        .is_write = true,
        .is_atomic = true
      };
      caml_mc_choice_t c = consult_strategy_locked(&ev, NULL, 0,
                                                   self_id, mc.step_count, false);
      if (c.action == MC_ACTION_HALT_EXECUTION) {
        _exit(CAML_MC_EXIT_HALTED);
      }
      pthread_mutex_unlock(&mc.lock);
      return 0;
    }
    if (m->owner == self_id) {
      pthread_mutex_unlock(&mc.lock);
      return EDEADLK;
    }
    m->waiters[self_id] = true;
    mc.domains[self_id].state = MC_DOM_BLOCKED_MUTEX;
    mc.domains[self_id].wait_obj = mut;
    schedule_locked(self_id, NULL);
  }
}

int caml_mc_mutex_try_lock(void *mut)
{
  int self_id = current_dom_id();
  pthread_mutex_lock(&mc.lock);

  schedule_before_op_locked(self_id, NULL);

  mc_mutex_entry_t *m = get_or_create_mutex_locked(mut);
  int ret;
  if (m->owner == -1) {
    m->owner = self_id;
    caml_mc_event_t ev = {
      .dom_id = self_id,
      .kind = MC_EV_MUTEX_TRY_LOCK,
      .addr = (uintptr_t)m->loc_id,
      .is_write = true,
      .is_atomic = true
    };
    (void)consult_strategy_locked(&ev, NULL, 0, self_id, mc.step_count, false);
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
  uint64_t loc_id = m->loc_id;
  unlock_mutex_internal_locked(m);
  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_UNLOCK,
    .addr = (uintptr_t)loc_id,
    .is_write = true,
    .is_atomic = true
  };
  (void)consult_strategy_locked(&ev, NULL, 0, self_id, mc.step_count, false);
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
  uint64_t loc_id = m->loc_id;
  unlock_mutex_internal_locked(m);

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_UNLOCK,
    .addr = (uintptr_t)loc_id,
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

  uint64_t mut_loc = m->loc_id;
  unlock_mutex_internal_locked(m);
  caml_mc_event_t unlock_ev = {
    .dom_id = self_id,
    .kind = MC_EV_MUTEX_UNLOCK,
    .addr = (uintptr_t)mut_loc,
    .is_write = true,
    .is_atomic = true
  };
  (void)consult_strategy_locked(&unlock_ev, NULL, 0, self_id, mc.step_count, false);

  mc_cond_entry_t *c = get_or_create_cond_locked(cond);
  c->waiters[self_id] = true;
  mc.domains[self_id].state = MC_DOM_BLOCKED_COND;
  mc.domains[self_id].wait_obj = cond;

  caml_mc_event_t ev = {
    .dom_id = self_id,
    .kind = MC_EV_COND_WAIT,
    .addr = (uintptr_t)c->loc_id,
    .is_write = true,
    .is_atomic = true
  };
  schedule_locked(self_id, &ev);

  for (;;) {
    m = get_or_create_mutex_locked(mut);
    if (m->owner == -1) {
      m->owner = self_id;
      caml_mc_event_t relock_ev = {
        .dom_id = self_id,
        .kind = MC_EV_MUTEX_LOCK,
        .addr = (uintptr_t)m->loc_id,
        .is_write = true,
        .is_atomic = true
      };
      (void)consult_strategy_locked(&relock_ev, NULL, 0, self_id, mc.step_count, false);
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
    .addr = (uintptr_t)c->loc_id,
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
    .addr = (uintptr_t)c->loc_id,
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
