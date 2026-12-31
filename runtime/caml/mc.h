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

#ifndef CAML_MC_H
#define CAML_MC_H

#ifdef CAML_INTERNALS

#include <stdbool.h>
#include <stdint.h>
#include "caml/config.h"
#include "caml/mlvalues.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Global fast-path flags (0 when OCAML_MC is not enabled). */
extern int caml_mc_enabled;
extern int caml_mc_full_mode;

/* Dedicated exit codes */
#define CAML_MC_EXIT_DEADLOCK   42
#define CAML_MC_EXIT_MAX_STEPS  43
#define CAML_MC_EXIT_REPLAY_ERR 44
#define CAML_MC_EXIT_HALTED     45 /* Strategy halted/pruned execution (not a bug) */

/* Event kinds reported by the runtime to the model checker.
   Structured to support randomized strategies (Random, PCT, Fair-PCT),
   Replay, and execution-graph DPOR strategies (TruSt). */
typedef enum {
  MC_EV_NONE = 0,
  MC_EV_DOMAIN_SPAWN,
  MC_EV_DOMAIN_EXIT,
  MC_EV_YIELD,
  MC_EV_READ,
  MC_EV_WRITE,
  MC_EV_ATOMIC_LOAD,
  MC_EV_ATOMIC_EXCHANGE,
  MC_EV_ATOMIC_CAS,
  MC_EV_ATOMIC_FETCH_ADD,
  MC_EV_MUTEX_LOCK,
  MC_EV_MUTEX_TRY_LOCK,
  MC_EV_MUTEX_UNLOCK,
  MC_EV_COND_WAIT,
  MC_EV_COND_SIGNAL,
  MC_EV_COND_BROADCAST
} caml_mc_event_kind_t;

typedef struct {
  int dom_id;
  caml_mc_event_kind_t kind;
  uintptr_t addr;      /* Target memory address, sync object, or child dom_id */
  bool is_write;
  bool is_atomic;
} caml_mc_event_t;

/* JMC-inspired scheduling action & choice returned by strategies */
typedef enum {
  MC_ACTION_CONTINUE = 0,
  MC_ACTION_HALT_TASK,
  MC_ACTION_HALT_EXECUTION
} caml_mc_action_t;

typedef struct {
  int next_dom;            /* Chosen runnable domain ID (-1 if none/halt) */
  caml_mc_action_t action; /* CONTINUE, HALT_TASK, or HALT_EXECUTION */
  bool has_value;          /* Optional value injection (for graph DPOR/TruSt) */
  intnat injected_value;
} caml_mc_choice_t;

/* Configuration passed to strategies on initialization */
typedef struct {
  uint64_t iterations;
  uint64_t seed;
  int pct_depth;
  uint64_t pct_steps;
  uint64_t fair_prefix;
  uint64_t max_steps;
  int full_mode;
  int verbose;
  int debug;
  const char *graph_dir;
  const char *trace_in;
  const char *trace_out;
} caml_mc_config_t;

/* Generic JMC-inspired Strategy interface with persistent cross-iteration state.
   Each strategy allocates and owns its own opaque [state] pointer, which lives
   in the coordinator process across all exploration iterations. */
typedef struct caml_mc_strategy {
  const char *name;
  void *state;

  /* One-time setup & teardown across the whole model-checking session */
  void (*init)(void *state, const caml_mc_config_t *cfg);
  void (*teardown)(void *state);

  /* Per-iteration lifecycle (mirrors JMC's hasNext / resetIteration / teardown) */
  bool (*has_next_iteration)(void *state, uint64_t iteration);
  void (*init_iteration)(void *state, uint64_t iteration);
  void (*teardown_iteration)(void *state, uint64_t iteration, int exit_code);

  /* Event notification & scheduling decision (mirrors JMC's updateEvent / nextTask) */
  caml_mc_action_t (*update_event)(void *state, const caml_mc_event_t *ev);
  caml_mc_choice_t (*next_task)(void *state, const int *runnable_ids,
                                int runnable_count, int current_dom_id,
                                uint64_t step);
} caml_mc_strategy_t;

/* Lifecycle & Multi-iteration coordinator */
void caml_mc_init(void);
void caml_mc_shutdown(void);
bool caml_mc_is_multi_run(void);
int  caml_mc_run_loop(code_t start_code, asize_t code_size);

/* Domain lifecycle hooks (called from runtime/domain.c) */
void caml_mc_domain_spawn(int child_unique_id);
void caml_mc_domain_start(int unique_id);
void caml_mc_domain_exit(int unique_id);
void caml_mc_cpu_relax(void);

/* Memory & atomic hooks (called from runtime/memory.c and runtime/interp.c) */
void caml_mc_before_atomic(caml_mc_event_kind_t kind, uintptr_t addr,
                           bool is_write);
void caml_mc_mem_access(uintptr_t addr, bool is_write);

/* Virtualized Mutex & Condition hooks (called from runtime/sync.c and domain.c) */
int  caml_mc_mutex_lock(void *mut);
int  caml_mc_mutex_try_lock(void *mut);
int  caml_mc_mutex_unlock(void *mut);
int  caml_mc_mutex_unlock_no_yield(void *mut);
void caml_mc_mutex_destroy(void *mut);

int  caml_mc_cond_wait(void *cond, void *mut);
int  caml_mc_cond_signal(void *cond);
int  caml_mc_cond_broadcast(void *cond);
int  caml_mc_cond_broadcast_no_yield(void *cond);
void caml_mc_cond_destroy(void *cond);

#ifdef __cplusplus
}
#endif

#endif /* CAML_INTERNALS */

#endif /* CAML_MC_H */
