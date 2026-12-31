/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*   OCaml Multicore Model Checker — SC TruSt DPOR Strategy               */
/*   Based on Kokologiannakis et al. (POPL 2022) & JMC TrustStrategy      */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

#define CAML_INTERNALS

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "caml/mc.h"
#include "mc_internal.h"

/* =========================================================================
 * Execution Graph Representation
 * ========================================================================= */

#define TRUST_MAX_DOMS    64
#define TRUST_MAX_EVENTS  2048
#define TRUST_MAX_LOCS    512
#define TRUST_INIT_NODE   0

typedef enum {
  TEV_INIT = 0,
  TEV_READ,
  TEV_WRITE,
  TEV_RMW,       /* Atomic CAS / EXCHANGE / FETCH_ADD */
  TEV_LOCK,      /* Mutex lock (modeled as exclusive RMW on mutex loc) */
  TEV_UNLOCK,    /* Mutex unlock (modeled as write on mutex loc) */
  TEV_SPAWN,
  TEV_EXIT,
  TEV_SYNC       /* Cond wait/signal/broadcast, yield */
} trust_ev_type_t;

typedef struct {
  int id;                /* Node index in graph->nodes[] (0 = INIT) */
  int dom_id;            /* Domain ID (-1 for INIT) */
  int po_idx;            /* 0-based program-order index in dom_id */
  int stamp;             /* Insertion stamp for TruSt ordering */
  trust_ev_type_t type;
  uint64_t loc;          /* Deterministic location ID (or child dom_id for SPAWN) */

  int rf;                /* Reads-from node ID (-1 if not a read/RMW/lock) */
  int co_prev;           /* Previous write in coherence order on loc (-1 if none) */
  int co_next;           /* Next write in coherence order on loc (-1 if none) */
  int causal_in;         /* Extra causal predecessor (e.g. SPAWN -> child[0]) */

  bool is_maximal;       /* True iff added maximally (TruSt maximality check) */
  bool revisitable;      /* True iff eligible for backward revisit */

  int vc[TRUST_MAX_DOMS]; /* porf vector clock (max po_idx per domain, -1=none) */
} trust_node_t;

typedef struct {
  trust_node_t *nodes;
  int num_nodes;
  int cap_nodes;

  int last_in_dom[TRUST_MAX_DOMS]; /* Last node ID in each domain (-1 if none) */
  int dom_count[TRUST_MAX_DOMS];   /* Number of events in each domain */
  int spawn_node[TRUST_MAX_DOMS];  /* Node ID of SPAWN that created dom (-1) */
  uint64_t waiting_cond[TRUST_MAX_DOMS]; /* Cond loc dom is blocked on (0=none) */
  int wake_node[TRUST_MAX_DOMS];   /* Node ID that woke dom from COND_WAIT (-1) */
} trust_graph_t;

/* A queued worklist item: a target execution graph + its SC replay schedule */
typedef struct {
  trust_graph_t graph;
  int *replay_doms;   /* Sequence of domain IDs (one per event in graph[1..]) */
  int replay_len;
} trust_work_item_t;

typedef struct {
  uint64_t max_iterations;
  int verbose;
  int debug;
  char graph_dir[512];
  FILE *index_fp;

  /* Persistent worklist (DFS stack of revisited graphs) */
  trust_work_item_t *worklist;
  int wl_len;
  int wl_cap;

  /* Stats */
  uint64_t explored_graphs;
  uint64_t pruned_inconsistent;
  uint64_t pruned_nonmaximal;

  /* Current iteration state */
  trust_graph_t cur_graph;
  int *cur_replay;
  int cur_replay_len;
  int cur_replay_pos;
  bool in_replay;
  int pending_spawn_dom;
} trust_state_t;

/* =========================================================================
 * Graph Helpers
 * ========================================================================= */

static void graph_init(trust_graph_t *g)
{
  g->cap_nodes = 128;
  g->nodes = (trust_node_t *)calloc((size_t)g->cap_nodes, sizeof(trust_node_t));
  g->num_nodes = 1; /* node 0 = INIT */
  for (int i = 0; i < TRUST_MAX_DOMS; i++) {
    g->last_in_dom[i] = -1;
    g->dom_count[i] = 0;
    g->spawn_node[i] = -1;
    g->waiting_cond[i] = 0;
    g->wake_node[i] = -1;
  }

  /* Initialize virtual INIT node (id 0) */
  trust_node_t *init = &g->nodes[TRUST_INIT_NODE];
  init->id = TRUST_INIT_NODE;
  init->dom_id = -1;
  init->po_idx = -1;
  init->stamp = 0;
  init->type = TEV_INIT;
  init->loc = 0;
  init->rf = -1;
  init->co_prev = -1;
  init->co_next = -1;
  init->causal_in = -1;
  init->is_maximal = true;
  init->revisitable = false;
  for (int i = 0; i < TRUST_MAX_DOMS; i++) init->vc[i] = -1;
}

static void graph_free(trust_graph_t *g)
{
  free(g->nodes);
  g->nodes = NULL;
  g->num_nodes = 0;
  g->cap_nodes = 0;
}

static void graph_copy(trust_graph_t *dst, const trust_graph_t *src)
{
  dst->num_nodes = src->num_nodes;
  dst->cap_nodes = src->num_nodes > 128 ? src->num_nodes : 128;
  dst->nodes = (trust_node_t *)malloc((size_t)dst->cap_nodes * sizeof(trust_node_t));
  memcpy(dst->nodes, src->nodes, (size_t)src->num_nodes * sizeof(trust_node_t));
  memcpy(dst->last_in_dom, src->last_in_dom, sizeof(src->last_in_dom));
  memcpy(dst->dom_count, src->dom_count, sizeof(src->dom_count));
  memcpy(dst->spawn_node, src->spawn_node, sizeof(src->spawn_node));
  memcpy(dst->waiting_cond, src->waiting_cond, sizeof(src->waiting_cond));
  memcpy(dst->wake_node, src->wake_node, sizeof(src->wake_node));
}

static bool is_write_type(trust_ev_type_t t)
{
  return t == TEV_INIT || t == TEV_WRITE || t == TEV_RMW ||
         t == TEV_LOCK || t == TEV_UNLOCK;
}

static bool is_read_type(trust_ev_type_t t)
{
  return t == TEV_READ || t == TEV_RMW || t == TEV_LOCK;
}

static void vc_join(int *dst, const int *src)
{
  for (int i = 0; i < TRUST_MAX_DOMS; i++) {
    if (src[i] > dst[i]) dst[i] = src[i];
  }
}

/* Returns true iff node a causally precedes node b (a <=_porf b) */
static bool porf_leq(const trust_graph_t *g, int a, int b)
{
  if (a == b || a == TRUST_INIT_NODE) return true;
  if (b == TRUST_INIT_NODE) return false;
  int adom = g->nodes[a].dom_id;
  if (adom < 0 || adom >= TRUST_MAX_DOMS) return false;
  return g->nodes[b].vc[adom] >= g->nodes[a].po_idx;
}

/* Recompute porf vector clocks in topological order of po + rf + causal_in.
   Returns false if a porf cycle exists. */
static bool recompute_vcs(trust_graph_t *g)
{
  int n = g->num_nodes;
  int *indeg = (int *)calloc((size_t)n, sizeof(int));
  int *po_next = (int *)malloc((size_t)n * sizeof(int));
  for (int i = 0; i < n; i++) po_next[i] = -1;

  int last[TRUST_MAX_DOMS];
  for (int d = 0; d < TRUST_MAX_DOMS; d++) last[d] = -1;

  for (int i = 1; i < n; i++) {
    trust_node_t *nd = &g->nodes[i];
    if (nd->dom_id >= 0 && nd->dom_id < TRUST_MAX_DOMS) {
      if (last[nd->dom_id] != -1) {
        po_next[last[nd->dom_id]] = i;
        indeg[i]++;
      }
      last[nd->dom_id] = i;
    }
    if (nd->rf > 0) indeg[i]++;
    if (nd->causal_in > 0) indeg[i]++;
  }

  /* Also build reverse adjacency for rf and causal_in via simple pass */
  int *queue = (int *)malloc((size_t)n * sizeof(int));
  int qh = 0, qt = 0;
  for (int i = 0; i < n; i++) {
    for (int d = 0; d < TRUST_MAX_DOMS; d++) g->nodes[i].vc[d] = -1;
    if (i > 0 && g->nodes[i].dom_id >= 0 && g->nodes[i].dom_id < TRUST_MAX_DOMS) {
      g->nodes[i].vc[g->nodes[i].dom_id] = g->nodes[i].po_idx;
    }
    if (indeg[i] == 0) queue[qt++] = i;
  }

  int visited = 0;
  while (qh < qt) {
    int u = queue[qh++];
    visited++;
    if (po_next[u] != -1) {
      int v = po_next[u];
      vc_join(g->nodes[v].vc, g->nodes[u].vc);
      if (--indeg[v] == 0) queue[qt++] = v;
    }
    for (int v = 1; v < n; v++) {
      if (g->nodes[v].rf == u) {
        vc_join(g->nodes[v].vc, g->nodes[u].vc);
        if (--indeg[v] == 0) queue[qt++] = v;
      }
      if (g->nodes[v].causal_in == u) {
        vc_join(g->nodes[v].vc, g->nodes[u].vc);
        if (--indeg[v] == 0) queue[qt++] = v;
      }
    }
  }

  free(indeg);
  free(po_next);
  free(queue);
  return visited == n;
}

/* Find the latest (co-maximal) write to [loc] in graph [g], excluding [exclude_id].
   Returns TRUST_INIT_NODE (0) if no explicit write to [loc] exists yet. */
static int find_co_max(const trust_graph_t *g, uint64_t loc, int exclude_id)
{
  int best = TRUST_INIT_NODE;
  for (int i = 1; i < g->num_nodes; i++) {
    if (i == exclude_id) continue;
    const trust_node_t *nd = &g->nodes[i];
    if (nd->loc == loc && is_write_type(nd->type) && nd->co_next == -1) {
      best = i;
    }
  }
  return best;
}

/* =========================================================================
 * SC Consistency Check & Linearization (Topological Sort of po U rf U co U fr)
 * =========================================================================
 * An execution graph G is SC-consistent iff (po U rf U co U fr U causal_in)
 * is acyclic, AND for every RMW/LOCK e, no write w sits between rf(e) and e
 * in co (atomicity).
 * If consistent, writes the linearized domain schedule into [out_doms]
 * (length = g->num_nodes - 1) and returns true.
 */
static bool sc_linearize(const trust_graph_t *g, int **out_doms, int *out_len)
{
  int n = g->num_nodes;
  if (n <= 1) {
    *out_doms = NULL;
    *out_len = 0;
    return true;
  }

  /* Atomicity check for RMW & LOCK: if e reads from w, e must be immediate
     co-successor of w (or w == INIT and e has co_prev == -1/0). */
  for (int i = 1; i < n; i++) {
    const trust_node_t *e = &g->nodes[i];
    if (e->type == TEV_RMW || e->type == TEV_LOCK) {
      if (e->rf == TRUST_INIT_NODE) {
        if (e->co_prev != -1 && e->co_prev != TRUST_INIT_NODE) return false;
      } else if (e->rf > 0) {
        if (e->co_prev != e->rf) return false;
      }
    }
  }

  /* Build adjacency matrix (bit-packed or byte matrix; n <= TRUST_MAX_EVENTS) */
  uint8_t *adj = (uint8_t *)calloc((size_t)n * (size_t)n, 1);
  int *indeg = (int *)calloc((size_t)n, sizeof(int));

  #define ADD_EDGE(u, v) do { \
    int u__ = (u), v__ = (v); \
    if (u__ > 0 && v__ > 0 && u__ != v__ && !adj[u__ * n + v__]) { \
      adj[u__ * n + v__] = 1; \
      indeg[v__]++; \
    } \
  } while (0)

  /* 1. po edges */
  int last[TRUST_MAX_DOMS];
  for (int d = 0; d < TRUST_MAX_DOMS; d++) last[d] = -1;
  for (int i = 1; i < n; i++) {
    int d = g->nodes[i].dom_id;
    if (d >= 0 && d < TRUST_MAX_DOMS) {
      if (last[d] != -1) ADD_EDGE(last[d], i);
      last[d] = i;
    }
  }

  /* 2. rf, causal_in, and co edges */
  for (int i = 1; i < n; i++) {
    const trust_node_t *e = &g->nodes[i];
    if (e->rf > 0) ADD_EDGE(e->rf, i);
    if (e->causal_in > 0) ADD_EDGE(e->causal_in, i);
    if (e->co_prev > 0) ADD_EDGE(e->co_prev, i);
  }

  /* 3. fr (from-read) edges:
        If r reads from w (or INIT), and w' is the co-successor of w on r.loc,
        then r < w' (so w' doesn't overwrite w before r reads it!).
        For INIT: r < every write w' that has co_prev == -1 or 0 on r.loc. */
  for (int i = 1; i < n; i++) {
    const trust_node_t *r = &g->nodes[i];
    if (!is_read_type(r->type)) continue;
    if (r->rf == TRUST_INIT_NODE) {
      for (int j = 1; j < n; j++) {
        if (j == i) continue;
        const trust_node_t *w = &g->nodes[j];
        if (w->loc == r->loc && is_write_type(w->type) &&
            (w->co_prev == -1 || w->co_prev == TRUST_INIT_NODE)) {
          ADD_EDGE(i, j);
        }
      }
    } else if (r->rf > 0) {
      int w_next = g->nodes[r->rf].co_next;
      if (w_next > 0 && w_next != i) {
        ADD_EDGE(i, w_next);
      }
    }
  }

  #undef ADD_EDGE

  /* Kahn's algorithm with deterministic tie-breaking (lowest dom_id first) */
  int *order = (int *)malloc((size_t)(n - 1) * sizeof(int));
  bool *done = (bool *)calloc((size_t)n, sizeof(bool));
  int placed = 0;

  while (placed < n - 1) {
    int pick = -1;
    for (int i = 1; i < n; i++) {
      if (!done[i] && indeg[i] == 0) {
        if (pick == -1 || g->nodes[i].dom_id < g->nodes[pick].dom_id ||
            (g->nodes[i].dom_id == g->nodes[pick].dom_id &&
             g->nodes[i].po_idx < g->nodes[pick].po_idx)) {
          pick = i;
        }
      }
    }
    if (pick == -1) {
      /* Cycle detected -> NOT SC-consistent! */
      free(adj);
      free(indeg);
      free(order);
      free(done);
      return false;
    }
    done[pick] = true;
    order[placed++] = g->nodes[pick].dom_id;
    for (int v = 1; v < n; v++) {
      if (adj[pick * n + v]) {
        indeg[v]--;
      }
    }
  }

  free(adj);
  free(indeg);
  free(done);

  *out_doms = order;
  *out_len = placed;
  return true;
}

/* =========================================================================
 * Worklist Management
 * ========================================================================= */

static void worklist_push(trust_state_t *st, const trust_graph_t *g,
                          int *replay_doms, int replay_len)
{
  if (st->wl_len == st->wl_cap) {
    st->wl_cap = st->wl_cap ? st->wl_cap * 2 : 64;
    st->worklist = (trust_work_item_t *)realloc(
      st->worklist, (size_t)st->wl_cap * sizeof(trust_work_item_t));
  }
  trust_work_item_t *item = &st->worklist[st->wl_len++];
  graph_copy(&item->graph, g);
  item->replay_doms = replay_doms;
  item->replay_len = replay_len;
}

/* =========================================================================
 * TruSt Forward & Backward Revisits (Kokologiannakis et al., POPL 2022)
 * ========================================================================= */

/* Insert write [w_id] into coherence order immediately after [after_id]
   (where after_id == TRUST_INIT_NODE means at the very head of co on loc). */
static void co_insert_after(trust_graph_t *g, int w_id, int after_id)
{
  uint64_t loc = g->nodes[w_id].loc;
  if (after_id == TRUST_INIT_NODE) {
    /* Find current head of co on loc */
    int old_head = -1;
    for (int i = 1; i < g->num_nodes; i++) {
      if (i != w_id && g->nodes[i].loc == loc && is_write_type(g->nodes[i].type) &&
          (g->nodes[i].co_prev == -1 || g->nodes[i].co_prev == TRUST_INIT_NODE)) {
        old_head = i;
        break;
      }
    }
    g->nodes[w_id].co_prev = TRUST_INIT_NODE;
    g->nodes[w_id].co_next = old_head;
    if (old_head != -1) g->nodes[old_head].co_prev = w_id;
  } else {
    int old_next = g->nodes[after_id].co_next;
    g->nodes[w_id].co_prev = after_id;
    g->nodes[w_id].co_next = old_next;
    g->nodes[after_id].co_next = w_id;
    if (old_next != -1) g->nodes[old_next].co_prev = w_id;
  }
}

/* Helper: returns true iff node [a] is in the pre-rf causal prefix of [r_id]
   (i.e. a == r_id, or a <=_porf po_prev(r_id), or a <=_porf causal_in(r_id)). */
static bool in_pre_rf_prefix(const trust_graph_t *g, int a, int r_id)
{
  if (a == r_id || a == TRUST_INIT_NODE) return true;
  const trust_node_t *r = &g->nodes[r_id];
  if (r->causal_in > 0 && porf_leq(g, a, r->causal_in)) return true;
  /* Find po predecessor of r_id */
  for (int i = r_id - 1; i >= 1; i--) {
    if (g->nodes[i].dom_id == r->dom_id) {
      return porf_leq(g, a, i);
    }
  }
  return false;
}

/* Build a restricted graph keeping only nodes where [keep[e]] is true.
   Writes old->new node ID mapping into [remap] (must have length g->num_nodes). */
static void build_restricted_graph(const trust_graph_t *g, const bool *keep,
                                   trust_graph_t *res, int *remap)
{
  int n = g->num_nodes;
  for (int i = 0; i < n; i++) remap[i] = -1;

  graph_init(res);
  remap[TRUST_INIT_NODE] = TRUST_INIT_NODE;

  for (int e = 1; e < n; e++) {
    if (!keep[e]) continue;
    if (res->num_nodes == res->cap_nodes) {
      res->cap_nodes *= 2;
      res->nodes = (trust_node_t *)realloc(
        res->nodes, (size_t)res->cap_nodes * sizeof(trust_node_t));
    }
    int nid = res->num_nodes++;
    remap[e] = nid;
    res->nodes[nid] = g->nodes[e];
    res->nodes[nid].id = nid;
    res->nodes[nid].stamp = nid;
    res->nodes[nid].co_prev = -1;
    res->nodes[nid].co_next = -1;
    int d = res->nodes[nid].dom_id;
    if (d >= 0 && d < TRUST_MAX_DOMS) {
      res->last_in_dom[d] = nid;
      res->dom_count[d]++;
    }
  }

  for (int e = 1; e < n; e++) {
    if (!keep[e]) continue;
    int nid = remap[e];
    if (g->nodes[e].rf >= 0) {
      res->nodes[nid].rf = remap[g->nodes[e].rf];
    }
    if (g->nodes[e].causal_in >= 0) {
      res->nodes[nid].causal_in = remap[g->nodes[e].causal_in];
    }
    if (g->nodes[e].type == TEV_SPAWN) {
      int child = (int)g->nodes[e].loc;
      if (child >= 0 && child < TRUST_MAX_DOMS) {
        res->spawn_node[child] = nid;
      }
    }
    if (is_write_type(g->nodes[e].type)) {
      int p = g->nodes[e].co_prev;
      while (p > 0 && !keep[p]) p = g->nodes[p].co_prev;
      int np = (p > 0) ? remap[p] : TRUST_INIT_NODE;
      res->nodes[nid].co_prev = np;
      if (np > 0) res->nodes[np].co_next = nid;
    }
  }
}

/* Forward revisits when a new READ / RMW / LOCK [r_id] is added to [g].
   Enumerates all alternative writes w != rf(r_id) to r_id.loc.
   For RMW/LOCK, if w already has a conflicting RMW/LOCK reader e_conf,
   performs a TruSt conflict revisit restricting the graph before e_conf. */
static void try_forward_revisits(trust_state_t *st, int r_id)
{
  const trust_graph_t *g = &st->cur_graph;
  const trust_node_t *r = &g->nodes[r_id];
  uint64_t loc = r->loc;
  int cur_rf = r->rf;
  int n = g->num_nodes;

  for (int w = 0; w < n; w++) {
    if (w == r_id || w == cur_rf) continue;
    if (w > 0) {
      if (g->nodes[w].loc != loc || !is_write_type(g->nodes[w].type)) continue;
      if (r->type == TEV_LOCK && g->nodes[w].type != TEV_UNLOCK) continue;
      if (porf_leq(g, r_id, w)) continue;
    }

    /* Check if r is an exclusive reader (RMW/LOCK) and w is already consumed
       by another RMW/LOCK e_conf. */
    int e_conf = -1;
    if (r->type == TEV_RMW || r->type == TEV_LOCK) {
      for (int i = 1; i < n; i++) {
        if (i == r_id) continue;
        if (g->nodes[i].loc == loc &&
            (g->nodes[i].type == TEV_RMW || g->nodes[i].type == TEV_LOCK) &&
            g->nodes[i].rf == w) {
          e_conf = i;
          break;
        }
      }
    }

    if (e_conf != -1) {
      /* TruSt RMW/LOCK conflict revisit: replace e_conf with r_id reading from w */
      if (!g->nodes[e_conf].revisitable) continue;
      if (in_pre_rf_prefix(g, e_conf, r_id)) continue;

      bool *keep = (bool *)calloc((size_t)n, sizeof(bool));
      keep[TRUST_INIT_NODE] = true;
      for (int e = 1; e < n; e++) {
        if (g->nodes[e].stamp < g->nodes[e_conf].stamp ||
            in_pre_rf_prefix(g, e, r_id)) {
          keep[e] = true;
        }
      }

      /* Maximality check on all deleted events */
      bool maximal = true;
      for (int e = 1; e < n; e++) {
        if (!keep[e] && !g->nodes[e].is_maximal) {
          maximal = false;
          break;
        }
      }
      if (!maximal) {
        st->pruned_nonmaximal++;
        free(keep);
        continue;
      }

      int *remap = (int *)malloc((size_t)n * sizeof(int));
      trust_graph_t res;
      build_restricted_graph(g, keep, &res, remap);

      int new_r = remap[r_id];
      int new_w = remap[w];
      if (new_r > 0 && new_w >= 0) {
        res.nodes[new_r].rf = new_w;
        res.nodes[new_r].is_maximal = false;
        res.nodes[new_r].revisitable = false;
        /* Unlink new_r from its old co position and insert right after new_w */
        int prev = res.nodes[new_r].co_prev;
        int next = res.nodes[new_r].co_next;
        if (prev > 0) res.nodes[prev].co_next = next;
        if (next > 0) res.nodes[next].co_prev = prev;
        res.nodes[new_r].co_prev = -1;
        res.nodes[new_r].co_next = -1;
        co_insert_after(&res, new_r, new_w);

        int *replay = NULL;
        int replay_len = 0;
        if (recompute_vcs(&res) && sc_linearize(&res, &replay, &replay_len)) {
          worklist_push(st, &res, replay, replay_len);
          if (st->verbose) {
            fprintf(stderr,
                    "[trust] queued RMW/LOCK revisit: r=%d(dom=%d) replaces e_conf=%d(dom=%d) <- w=%d loc=0x%" PRIx64 " (nodes=%d)\n",
                    r_id, r->dom_id, e_conf, g->nodes[e_conf].dom_id, w, loc, res.num_nodes);
          }
        } else {
          st->pruned_inconsistent++;
        }
      }
      graph_free(&res);
      free(remap);
      free(keep);
      continue;
    }

    trust_graph_t cand;
    graph_copy(&cand, g);
    cand.nodes[r_id].rf = w;
    cand.nodes[r_id].is_maximal = false;

    if (r->type == TEV_RMW || r->type == TEV_LOCK) {
      int prev = cand.nodes[r_id].co_prev;
      int next = cand.nodes[r_id].co_next;
      if (prev > 0) cand.nodes[prev].co_next = next;
      if (next > 0) cand.nodes[next].co_prev = prev;
      cand.nodes[r_id].co_prev = -1;
      cand.nodes[r_id].co_next = -1;
      co_insert_after(&cand, r_id, w);
    }

    int *replay = NULL;
    int replay_len = 0;
    if (recompute_vcs(&cand) && sc_linearize(&cand, &replay, &replay_len)) {
      worklist_push(st, &cand, replay, replay_len);
      if (st->verbose) {
        fprintf(stderr,
                "[trust] queued FORWARD revisit: read=%d(dom=%d) <- write=%d(dom=%d) loc=0x%" PRIx64 "\n",
                r_id, r->dom_id, w, cand.nodes[w].dom_id, loc);
      }
    } else {
      st->pruned_inconsistent++;
    }
    graph_free(&cand);
  }
}

/* Backward revisits when a new WRITE / RMW / UNLOCK [w_id] is added to [g].
   Implements TruSt's maximal-extension check so each graph is visited once! */
static void try_backward_revisits(trust_state_t *st, int w_id)
{
  const trust_graph_t *g = &st->cur_graph;
  const trust_node_t *w = &g->nodes[w_id];
  uint64_t loc = w->loc;

  for (int r_id = 1; r_id < g->num_nodes; r_id++) {
    if (r_id == w_id) continue;
    const trust_node_t *r = &g->nodes[r_id];
    if (r->loc != loc || !is_read_type(r->type)) continue;
    if (!r->revisitable) continue;
    /* For LOCK, only UNLOCK can backward-revisit LOCK */
    if (r->type == TEV_LOCK && w->type != TEV_UNLOCK) continue;
    /* Cannot revisit a read that causally precedes w */
    if (porf_leq(g, r_id, w_id)) continue;

    /* Compute keep set: { e | stamp(e) <= stamp(r) OR e <=_porf w } */
    int n = g->num_nodes;
    bool *keep = (bool *)calloc((size_t)n, sizeof(bool));
    keep[TRUST_INIT_NODE] = true;
    for (int e = 1; e < n; e++) {
      if (g->nodes[e].stamp <= r->stamp || porf_leq(g, e, w_id)) {
        keep[e] = true;
      }
    }

    /* TruSt Maximal Extension Check:
       Every deleted event e (!keep[e]) must have been added maximally! */
    bool maximal = true;
    for (int e = 1; e < n; e++) {
      if (!keep[e] && !g->nodes[e].is_maximal) {
        maximal = false;
        break;
      }
    }

    if (!maximal) {
      st->pruned_nonmaximal++;
      free(keep);
      continue;
    }

    /* Build restricted graph G_res containing only kept nodes */
    int *remap = (int *)malloc((size_t)n * sizeof(int));
    for (int i = 0; i < n; i++) remap[i] = -1;

    trust_graph_t res;
    graph_init(&res);
    remap[TRUST_INIT_NODE] = TRUST_INIT_NODE;

    for (int e = 1; e < n; e++) {
      if (!keep[e]) continue;
      if (res.num_nodes == res.cap_nodes) {
        res.cap_nodes *= 2;
        res.nodes = (trust_node_t *)realloc(
          res.nodes, (size_t)res.cap_nodes * sizeof(trust_node_t));
      }
      int nid = res.num_nodes++;
      remap[e] = nid;
      res.nodes[nid] = g->nodes[e];
      res.nodes[nid].id = nid;
      res.nodes[nid].stamp = nid;
      res.nodes[nid].co_prev = -1;
      res.nodes[nid].co_next = -1;
      int d = res.nodes[nid].dom_id;
      if (d >= 0 && d < TRUST_MAX_DOMS) {
        res.last_in_dom[d] = nid;
        res.dom_count[d]++;
      }
    }

    /* Remap rf, causal_in, and co edges among kept nodes */
    for (int e = 1; e < n; e++) {
      if (!keep[e]) continue;
      int nid = remap[e];
      if (g->nodes[e].rf >= 0) {
        res.nodes[nid].rf = remap[g->nodes[e].rf];
      }
      if (g->nodes[e].causal_in >= 0) {
        res.nodes[nid].causal_in = remap[g->nodes[e].causal_in];
      }
      if (g->nodes[e].type == TEV_SPAWN) {
        int child = (int)g->nodes[e].loc;
        if (child >= 0 && child < TRUST_MAX_DOMS) {
          res.spawn_node[child] = nid;
        }
      }
      /* Rebuild co chain among kept writes in their existing order */
      if (is_write_type(g->nodes[e].type)) {
        int p = g->nodes[e].co_prev;
        while (p > 0 && !keep[p]) p = g->nodes[p].co_prev;
        int np = (p > 0) ? remap[p] : TRUST_INIT_NODE;
        res.nodes[nid].co_prev = np;
        if (np > 0) res.nodes[np].co_next = nid;
      }
    }

    /* Redirect rf(r') <- w' and mark r' non-maximal & non-revisitable */
    int new_r = remap[r_id];
    int new_w = remap[w_id];
    res.nodes[new_r].rf = new_w;
    res.nodes[new_r].is_maximal = false;
    res.nodes[new_r].revisitable = false;

    /* If r' is an RMW or LOCK, place r' immediately after w' in co */
    if (res.nodes[new_r].type == TEV_RMW || res.nodes[new_r].type == TEV_LOCK) {
      int prev = res.nodes[new_r].co_prev;
      int next = res.nodes[new_r].co_next;
      if (prev > 0) res.nodes[prev].co_next = next;
      if (next > 0) res.nodes[next].co_prev = prev;
      res.nodes[new_r].co_prev = -1;
      res.nodes[new_r].co_next = -1;
      co_insert_after(&res, new_r, new_w);
    }

    int *replay = NULL;
    int replay_len = 0;
    if (recompute_vcs(&res) && sc_linearize(&res, &replay, &replay_len)) {
      worklist_push(st, &res, replay, replay_len);
      if (st->verbose) {
        fprintf(stderr,
                "[trust] queued BACKWARD revisit: read=%d(dom=%d) <- write=%d(dom=%d) loc=0x%" PRIx64 " (nodes=%d)\n",
                r_id, r->dom_id, w_id, w->dom_id, loc, res.num_nodes);
      }
    } else {
      st->pruned_inconsistent++;
    }

    graph_free(&res);
    free(remap);
    free(keep);
  }
}

/* =========================================================================
 * Debug Execution Graph Export (Graphviz DOT)
 * ========================================================================= */

static const char *trust_ev_type_name(trust_ev_type_t t)
{
  switch (t) {
    case TEV_INIT:   return "INIT";
    case TEV_READ:   return "READ";
    case TEV_WRITE:  return "WRITE";
    case TEV_RMW:    return "RMW";
    case TEV_LOCK:   return "LOCK";
    case TEV_UNLOCK: return "UNLOCK";
    case TEV_SPAWN:  return "SPAWN";
    case TEV_EXIT:   return "EXIT";
    case TEV_SYNC:   return "SYNC";
    default:         return "EV";
  }
}

static const char *trust_ev_color(trust_ev_type_t t)
{
  switch (t) {
    case TEV_INIT:   return "#e0e0e0";
    case TEV_READ:   return "#d6eaf8";
    case TEV_WRITE:  return "#d4efdf";
    case TEV_RMW:    return "#fcf3cf";
    case TEV_LOCK:   return "#fadbd8";
    case TEV_UNLOCK: return "#fdebd0";
    case TEV_SPAWN:  return "#e8daef";
    case TEV_EXIT:   return "#ebdef0";
    default:         return "#f2f3f4";
  }
}

static const char *trust_status_name(int exit_code)
{
  if (exit_code == 0) return "PASS";
  if (exit_code == CAML_MC_EXIT_DEADLOCK) return "DEADLOCK";
  if (exit_code == CAML_MC_EXIT_MAX_STEPS) return "MAX_STEPS";
  if (exit_code == CAML_MC_EXIT_HALTED) return "HALTED";
  return "BUG";
}

static void trust_dump_graph_dot(trust_state_t *st, uint64_t iter,
                                 int exit_code)
{
  if (!st->debug || st->graph_dir[0] == '\0') return;

  const trust_graph_t *g = &st->cur_graph;
  const char *status = trust_status_name(exit_code);
  char filename[64];
  char fullpath[600];
  snprintf(filename, sizeof(filename), "graph_%04" PRIu64 "_%s.dot",
           iter, status);
  snprintf(fullpath, sizeof(fullpath), "%s/%s", st->graph_dir, filename);

  FILE *f = fopen(fullpath, "w");
  if (!f) return;

  fprintf(f, "digraph G_%" PRIu64 " {\n", iter);
  fprintf(f, "  rankdir=TB;\n");
  fprintf(f, "  node [shape=box, style=\"filled,rounded\", fontname=\"Helvetica\", fontsize=10];\n");
  fprintf(f, "  edge [fontname=\"Helvetica\", fontsize=9];\n");
  fprintf(f, "  label=\"Iteration %" PRIu64 " — %s (exit=%d, events=%d)\";\n",
          iter, status, exit_code, g->num_nodes - 1);
  fprintf(f, "  labelloc=t;\n\n");

  /* INIT node */
  fprintf(f, "  n0 [label=\"INIT (0)\", shape=ellipse, fillcolor=\"#e0e0e0\"];\n\n");

  /* Find max domain id present in graph */
  int max_dom = -1;
  for (int i = 1; i < g->num_nodes; i++) {
    if (g->nodes[i].dom_id > max_dom) max_dom = g->nodes[i].dom_id;
  }

  /* Emit per-domain clusters and po edges */
  for (int d = 0; d <= max_dom; d++) {
    bool has_any = false;
    for (int i = 1; i < g->num_nodes; i++) {
      if (g->nodes[i].dom_id == d) { has_any = true; break; }
    }
    if (!has_any) continue;

    fprintf(f, "  subgraph cluster_dom_%d {\n", d);
    fprintf(f, "    label=\"Domain %d\";\n", d);
    fprintf(f, "    style=dashed; color=\"#7f8c8d\";\n");
    int prev = -1;
    for (int i = 1; i < g->num_nodes; i++) {
      const trust_node_t *nd = &g->nodes[i];
      if (nd->dom_id != d) continue;
      const char *border = nd->is_maximal ? "filled,rounded" : "filled,rounded,bold";
      const char *bcolor = nd->is_maximal ? "#2c3e50" : "#c0392b";
      fprintf(f,
              "    n%d [label=\"(%d,%d) %s\\nloc=0x%" PRIx64 "%s\", "
              "fillcolor=\"%s\", style=\"%s\", color=\"%s\"];\n",
              nd->id, nd->dom_id, nd->po_idx,
              trust_ev_type_name(nd->type), nd->loc,
              nd->is_maximal ? "" : " [revisited]",
              trust_ev_color(nd->type), border, bcolor);
      if (prev != -1) {
        fprintf(f, "    n%d -> n%d [label=\"po\", color=\"#2c3e50\", weight=10];\n",
                prev, nd->id);
      }
      prev = nd->id;
    }
    fprintf(f, "  }\n\n");
  }

  /* Emit rf (green), co (red), and causal (blue dashed) edges */
  for (int i = 1; i < g->num_nodes; i++) {
    const trust_node_t *nd = &g->nodes[i];
    if (nd->rf >= 0) {
      fprintf(f, "  n%d -> n%d [label=\"rf\", color=\"#27ae60\", fontcolor=\"#27ae60\"];\n",
              nd->rf, nd->id);
    }
    if (nd->co_prev > 0) {
      fprintf(f, "  n%d -> n%d [label=\"co\", color=\"#e74c3c\", fontcolor=\"#e74c3c\"];\n",
              nd->co_prev, nd->id);
    }
    if (nd->causal_in > 0) {
      const char *clabel = (g->nodes[nd->causal_in].type == TEV_SPAWN) ? "spawn" : "wake";
      fprintf(f, "  n%d -> n%d [label=\"%s\", style=dashed, color=\"#2980b9\", fontcolor=\"#2980b9\"];\n",
              nd->causal_in, nd->id, clabel);
    }
  }

  fprintf(f, "}\n");
  fclose(f);

  if (st->index_fp) {
    fprintf(st->index_fp, "%" PRIu64 "\t%s\t%d\t%d\t%s\n",
            iter, status, exit_code, g->num_nodes - 1, filename);
    fflush(st->index_fp);
  }
}

/* =========================================================================
 * caml_mc_strategy_t Implementation
 * ========================================================================= */

static trust_ev_type_t map_event_kind(caml_mc_event_kind_t k)
{
  switch (k) {
    case MC_EV_READ:
    case MC_EV_ATOMIC_LOAD:
      return TEV_READ;
    case MC_EV_WRITE:
      return TEV_WRITE;
    case MC_EV_ATOMIC_EXCHANGE:
    case MC_EV_ATOMIC_CAS:
    case MC_EV_ATOMIC_FETCH_ADD:
      return TEV_RMW;
    case MC_EV_MUTEX_LOCK:
    case MC_EV_MUTEX_TRY_LOCK:
      return TEV_LOCK;
    case MC_EV_MUTEX_UNLOCK:
      return TEV_UNLOCK;
    case MC_EV_DOMAIN_SPAWN:
      return TEV_SPAWN;
    case MC_EV_DOMAIN_EXIT:
      return TEV_EXIT;
    default:
      return TEV_SYNC;
  }
}

static void trust_init(void *vstate, const caml_mc_config_t *cfg)
{
  trust_state_t *st = (trust_state_t *)vstate;
  memset(st, 0, sizeof(*st));
  st->max_iterations = cfg->iterations > 1 ? cfg->iterations : 100000;
  st->verbose = cfg->verbose;
  st->debug = cfg->debug;
  if (st->debug && cfg->graph_dir && cfg->graph_dir[0] != '\0') {
    strncpy(st->graph_dir, cfg->graph_dir, sizeof(st->graph_dir) - 1);
    mkdir(st->graph_dir, 0755);
    char idx_path[600];
    snprintf(idx_path, sizeof(idx_path), "%s/index.tsv", st->graph_dir);
    st->index_fp = fopen(idx_path, "w");
    if (st->index_fp) {
      fprintf(st->index_fp, "iter\tstatus\texit_code\tevents\tdot_file\n");
      fflush(st->index_fp);
    }
  }

  /* Push initial empty graph onto worklist to seed iteration 1 */
  trust_graph_t empty;
  graph_init(&empty);
  worklist_push(st, &empty, NULL, 0);
  graph_free(&empty);
}

static void trust_teardown(void *vstate)
{
  trust_state_t *st = (trust_state_t *)vstate;
  for (int i = 0; i < st->wl_len; i++) {
    graph_free(&st->worklist[i].graph);
    free(st->worklist[i].replay_doms);
  }
  free(st->worklist);
  graph_free(&st->cur_graph);
  free(st->cur_replay);
  if (st->index_fp) {
    fclose(st->index_fp);
    st->index_fp = NULL;
  }
  fprintf(stderr,
          "[trust] Summary: explored=%" PRIu64 " graphs, pruned_inconsistent=%" PRIu64 ", pruned_nonmaximal=%" PRIu64 "\n",
          st->explored_graphs, st->pruned_inconsistent, st->pruned_nonmaximal);
  if (st->debug && st->graph_dir[0] != '\0') {
    fprintf(stderr, "[trust] Execution graphs saved to: %s\n", st->graph_dir);
  }
  free(st);
}

static bool trust_has_next_iteration(void *vstate, uint64_t iteration)
{
  trust_state_t *st = (trust_state_t *)vstate;
  return st->wl_len > 0 && iteration <= st->max_iterations;
}

static void trust_init_iteration(void *vstate, uint64_t iteration)
{
  trust_state_t *st = (trust_state_t *)vstate;
  (void)iteration;

  graph_free(&st->cur_graph);
  free(st->cur_replay);

  /* Pop next target graph from DFS worklist */
  trust_work_item_t item = st->worklist[--st->wl_len];
  st->cur_graph = item.graph;
  st->cur_replay = item.replay_doms;
  st->cur_replay_len = item.replay_len;
  st->cur_replay_pos = 0;
  st->in_replay = (st->cur_replay_len > 0);
  st->pending_spawn_dom = -1;
}

static void trust_teardown_iteration(void *vstate, uint64_t iteration,
                                     int exit_code)
{
  trust_state_t *st = (trust_state_t *)vstate;
  trust_dump_graph_dot(st, iteration, exit_code);
  if (exit_code != CAML_MC_EXIT_HALTED) {
    st->explored_graphs++;
  }
}

static caml_mc_action_t trust_update_event(void *vstate,
                                           const caml_mc_event_t *ev)
{
  trust_state_t *st = (trust_state_t *)vstate;
  if (!ev || ev->kind == MC_EV_NONE) return MC_ACTION_CONTINUE;

  /* While replaying the prefix of a revisited graph, those events are
     already in st->cur_graph — advance replay cursor without duplicating! */
  if (st->in_replay) {
    st->cur_replay_pos++;
    if (st->cur_replay_pos >= st->cur_replay_len) {
      st->in_replay = false;
    }
    return MC_ACTION_CONTINUE;
  }

  /* Live maximal extension: append event to cur_graph */
  trust_graph_t *g = &st->cur_graph;
  if (g->num_nodes >= TRUST_MAX_EVENTS) {
    return MC_ACTION_HALT_EXECUTION;
  }
  if (g->num_nodes == g->cap_nodes) {
    g->cap_nodes *= 2;
    g->nodes = (trust_node_t *)realloc(
      g->nodes, (size_t)g->cap_nodes * sizeof(trust_node_t));
  }

  int dom = ev->dom_id;
  if (dom < 0 || dom >= TRUST_MAX_DOMS) return MC_ACTION_CONTINUE;

  trust_ev_type_t type = map_event_kind(ev->kind);
  uint64_t loc = (uint64_t)ev->addr;

  int nid = g->num_nodes++;
  trust_node_t *nd = &g->nodes[nid];
  memset(nd, 0, sizeof(*nd));
  nd->id = nid;
  nd->dom_id = dom;
  nd->po_idx = g->dom_count[dom]++;
  nd->stamp = nid;
  nd->type = type;
  nd->loc = loc;
  nd->rf = -1;
  nd->co_prev = -1;
  nd->co_next = -1;
  nd->causal_in = -1;
  nd->is_maximal = true;
  nd->revisitable = is_read_type(type);

  for (int d = 0; d < TRUST_MAX_DOMS; d++) nd->vc[d] = -1;
  nd->vc[dom] = nd->po_idx;

  /* Program-order predecessor */
  int po_prev = g->last_in_dom[dom];
  if (po_prev != -1) {
    vc_join(nd->vc, g->nodes[po_prev].vc);
    if (g->wake_node[dom] != -1) {
      nd->causal_in = g->wake_node[dom];
      vc_join(nd->vc, g->nodes[nd->causal_in].vc);
      g->wake_node[dom] = -1;
      g->waiting_cond[dom] = 0;
    }
  } else if (g->spawn_node[dom] != -1) {
    /* First event of spawned domain is causally after its SPAWN event */
    nd->causal_in = g->spawn_node[dom];
    vc_join(nd->vc, g->nodes[nd->causal_in].vc);
  }
  g->last_in_dom[dom] = nid;

  /* Track condition-variable wait/wake causality (covers Condition & Domain.join) */
  if (ev->kind == MC_EV_COND_WAIT) {
    g->waiting_cond[dom] = loc;
  } else if (ev->kind == MC_EV_COND_SIGNAL || ev->kind == MC_EV_COND_BROADCAST) {
    for (int d = 0; d < TRUST_MAX_DOMS; d++) {
      if (g->waiting_cond[d] == loc && g->wake_node[d] == -1) {
        g->wake_node[d] = nid;
      }
    }
  } else if (ev->kind == MC_EV_DOMAIN_EXIT) {
    /* Domain exit broadcasts term_sync.cond without a separate COND_BROADCAST */
    for (int d = 0; d < TRUST_MAX_DOMS; d++) {
      if (g->waiting_cond[d] != 0 && g->wake_node[d] == -1) {
        g->wake_node[d] = nid;
      }
    }
  }

  if (type == TEV_SPAWN) {
    int child = (int)loc;
    if (child >= 0 && child < TRUST_MAX_DOMS) {
      g->spawn_node[child] = nid;
    }
    return MC_ACTION_CONTINUE;
  }

  /* Wire rf (latest write in SC) and co (append at tail) */
  if (is_read_type(type)) {
    int latest_w = find_co_max(g, loc, nid);
    /* For LOCK, find latest UNLOCK (or INIT) */
    if (type == TEV_LOCK && latest_w > 0 && g->nodes[latest_w].type != TEV_UNLOCK) {
      int p = g->nodes[latest_w].co_prev;
      while (p > 0 && g->nodes[p].type != TEV_UNLOCK) p = g->nodes[p].co_prev;
      latest_w = (p > 0) ? p : TRUST_INIT_NODE;
    }
    nd->rf = latest_w;
    if (latest_w > 0) {
      vc_join(nd->vc, g->nodes[latest_w].vc);
    }
  }

  if (is_write_type(type)) {
    int prev_w = find_co_max(g, loc, nid);
    nd->co_prev = prev_w;
    nd->co_next = -1;
    if (prev_w > 0) {
      g->nodes[prev_w].co_next = nid;
    }
  }

  /* Trigger TruSt revisits! */
  if (is_read_type(type)) {
    try_forward_revisits(st, nid);
  }
  if (is_write_type(type)) {
    try_backward_revisits(st, nid);
  }

  return MC_ACTION_CONTINUE;
}

static caml_mc_choice_t trust_next_task(void *vstate,
                                        const int *runnable, int count,
                                        int current_dom, uint64_t step)
{
  trust_state_t *st = (trust_state_t *)vstate;
  (void)current_dom; (void)step;

  caml_mc_choice_t c;
  c.action = MC_ACTION_CONTINUE;
  c.has_value = false;
  c.injected_value = 0;

  /* During replay of a revisited graph prefix, follow the linearized schedule */
  if (st->in_replay && st->cur_replay_pos < st->cur_replay_len) {
    int want = st->cur_replay[st->cur_replay_pos];
    for (int i = 0; i < count; i++) {
      if (runnable[i] == want) {
        c.next_dom = want;
        return c;
      }
    }
    /* If the target domain is not runnable at this point (e.g., blocked on
       a different branch or mutex), halt this pruned path cleanly. */
    c.next_dom = -1;
    c.action = MC_ACTION_HALT_EXECUTION;
    return c;
  }

  /* Outside replay: canonical deterministic scheduling (lowest runnable dom_id).
     TruSt explores alternative interleavings via forward/backward revisits! */
  int best = runnable[0];
  for (int i = 1; i < count; i++) {
    if (runnable[i] < best) best = runnable[i];
  }
  c.next_dom = best;
  return c;
}

static void caml_mc_trust_setup(caml_mc_strategy_t *strat)
{
  strat->name = "trust";
  strat->state = calloc(1, sizeof(trust_state_t));
  strat->init = trust_init;
  strat->teardown = trust_teardown;
  strat->has_next_iteration = trust_has_next_iteration;
  strat->init_iteration = trust_init_iteration;
  strat->teardown_iteration = trust_teardown_iteration;
  strat->update_event = trust_update_event;
  strat->next_task = trust_next_task;
}
