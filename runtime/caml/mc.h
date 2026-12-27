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

/* Event kinds reported by the runtime to the model checker.
   Structured to support both randomized strategies (Random, PCT, Fair-PCT)
   and future execution-graph / DPOR (TruSt) strategies. */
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
  uintptr_t addr;      /* Target memory address or sync object pointer */
  bool is_write;
  bool is_atomic;
} caml_mc_event_t;

/* Pluggable scheduling strategy interface */
typedef struct caml_mc_strategy {
  const char *name;
  void (*init)(void *ctx, uint64_t seed, int pct_depth, uint64_t pct_steps,
               uint64_t fair_prefix, const char *trace_in);
  void (*destroy)(void *ctx);
  void (*on_spawn)(void *ctx, int parent_id, int child_id);
  void (*on_exit)(void *ctx, int dom_id);
  void (*on_event)(void *ctx, const caml_mc_event_t *ev);
  int  (*pick_next)(void *ctx, const int *runnable_ids, int runnable_count,
                    int current_dom_id, uint64_t step);
  void *ctx;
} caml_mc_strategy_t;

/* Lifecycle */
void caml_mc_init(void);
void caml_mc_shutdown(void);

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
