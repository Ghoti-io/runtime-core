/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Runtime-core.
 *
 * Ghoti.io Runtime-core is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Runtime-core is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * Requests and ports (AD-4, AD-19).
 *
 * The context's request word is atomic and is the only thing the poll's fast
 * path reads. A port is the one way another thread writes to it: under the
 * port's mutex, so that a post and the context's destruction cannot overlap,
 * and so that a context waiting on the condition variable cannot miss a wake.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "cond_clock_internal.h"
#include "context_internal.h"
#include "group_internal.h"
#include "wait_internal.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define WORD_BIT(kind) (UINT64_C(1) << (kind))
#define OVERFLOW_SIGNAL WORD_BIT(63)
/* The requests a follower receives from its leader: the two that stop a run. */
#define FOLLOWED_BITS (WORD_BIT(GRCORE_REQUEST_TERMINATE) | WORD_BIT(GRCORE_REQUEST_TIME))

struct GRCORE_Port {
  GRCORE_Group * group;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  GRCORE_Context * context; ///< NULL once the context is destroyed. Guarded.
  size_t refs;              ///< `__atomic` builtins only.
  uint64_t * overflow;      ///< Bit i is kind 63 + i. Guarded.
  size_t overflow_words;
  size_t overflow_set;      ///< How many bits are set. Guarded.
  /** Notified asynchronous waits not yet taken, oldest first (wait.c).
   *  Guarded; the port frees what is left. */
  GRCORE_WaitNode * resolved_head;
  GRCORE_WaitNode * resolved_tail;
};

/* Whether `kind` is one a post or a clear may name, and so one that has to be
 * defined if it is a service kind. */
static bool kind_defined(
    const GRCORE_Context * context, GRCORE_RequestKind kind) {
  return kind < GRCORE_REQUEST_FIRST_KEYED ||
      kind - GRCORE_REQUEST_FIRST_KEYED <
      __atomic_load_n(&context->kind_count, __ATOMIC_ACQUIRE);
}

GRCORE_Result grcore_context_request_kind(GRCORE_Context * context,
    const GRCORE_Key * key, GRCORE_RequestKind * out_kind) {
  if (context == NULL || !grcore_key_valid(key) || out_kind == NULL ||
      !grcore_context_owned_by_caller(context) || context->tearing_down ||
      context->config == GRCORE_CONFIG_RUNNING) {
    return GRCORE_ERR_INVALID;
  }
  uint32_t count = context->kind_count;
  if (count >= UINT32_MAX - GRCORE_REQUEST_FIRST_KEYED) {
    return GRCORE_ERR_LIMIT;
  }
  if (count == context->kind_capacity) {
    const GRCORE_Allocator * a = context->group->allocator;
    size_t capacity = count == 0 ? 8 : (size_t)count * 2;
    const GRCORE_Key ** grown =
        a->realloc_fn(a->ctx, context->kind_keys, capacity * sizeof *grown);
    if (grown == NULL) {
      return GRCORE_ERR_OOM;
    }
    context->kind_keys = grown;
    context->kind_capacity = capacity;
  }
  /* The poll's copy of the overflow set must be able to hold this kind. */
  GRCORE_RequestKind kind = GRCORE_REQUEST_FIRST_KEYED + count;
  if (kind >= GRCORE_REQUEST_WORD_KINDS) {
    size_t words = (size_t)(kind - GRCORE_REQUEST_WORD_KINDS) / 64 + 1;
    if (words > context->poll_overflow_words) {
      const GRCORE_Allocator * a = context->group->allocator;
      uint64_t * grown =
          a->realloc_fn(a->ctx, context->poll_overflow, words * sizeof *grown);
      if (grown == NULL) {
        return GRCORE_ERR_OOM;
      }
      memset(grown + context->poll_overflow_words, 0,
          (words - context->poll_overflow_words) * sizeof *grown);
      context->poll_overflow = grown;
      context->poll_overflow_words = words;
    }
  }
  context->kind_keys[count] = key;
  /* Release: a port that sees the new count may post the new kind. */
  __atomic_store_n(&context->kind_count, count + 1, __ATOMIC_RELEASE);
  *out_kind = GRCORE_REQUEST_FIRST_KEYED + count;
  return GRCORE_OK;
}

const GRCORE_Key * grcore_context_request_kind_key(
    const GRCORE_Context * context, GRCORE_RequestKind kind) {
  if (context == NULL || kind < GRCORE_REQUEST_FIRST_KEYED ||
      kind - GRCORE_REQUEST_FIRST_KEYED >= context->kind_count) {
    return NULL;
  }
  return context->kind_keys[kind - GRCORE_REQUEST_FIRST_KEYED];
}

static GRCORE_Result port_create(GRCORE_Context * context, GRCORE_Port ** out) {
  GRCORE_Group * group = context->group;
  const GRCORE_Allocator * a = &group->counting.allocator;
  GRCORE_Port * p = a->calloc_fn(a->ctx, 1, sizeof *p);
  if (p == NULL) {
    return GRCORE_ERR_OOM;
  }
  if (pthread_mutex_init(&p->mutex, NULL) != 0) {
    a->free_fn(a->ctx, p);
    return GRCORE_ERR_OOM;
  }
  if (grcore_cond_init(&p->cond) != 0) {
    pthread_mutex_destroy(&p->mutex);
    a->free_fn(a->ctx, p);
    return GRCORE_ERR_OOM;
  }
  p->group = group;
  p->context = context;
  p->refs = 1; /* the context's */
  grcore_group_port_enter(group);
  *out = p;
  return GRCORE_OK;
}

static void port_free(GRCORE_Port * p) {
  GRCORE_Group * group = p->group;
  const GRCORE_Allocator * a = &group->counting.allocator;
  while (p->resolved_head != NULL) {
    GRCORE_WaitNode * n = p->resolved_head;
    p->resolved_head = n->rnext;
    grcore_wait_node_free(group, n);
  }
  pthread_cond_destroy(&p->cond);
  pthread_mutex_destroy(&p->mutex);
  a->free_fn(a->ctx, p->overflow);
  a->free_fn(a->ctx, p);
  /* Last, because the group may be destroyed as soon as the count drops. */
  grcore_group_port_leave(group);
}

GRCORE_Result grcore_context_port_ensure(
    GRCORE_Context * context, GRCORE_Port ** out_port) {
  if (context->port == NULL) {
    GRCORE_Port * p;
    GRCORE_Result r = port_create(context, &p);
    if (r != GRCORE_OK) {
      return r;
    }
    /* A post to the leader reads it to wake this context (mirror_locked).
     * Under the lock, either that post sees the port, or this context sees the
     * request that post set when it next looks, before it sleeps. */
    GCU_MUTEX_LOCK(context->group->follow_mutex);
    context->port = p;
    GCU_MUTEX_UNLOCK(context->group->follow_mutex);
  }
  *out_port = context->port;
  return GRCORE_OK;
}

GRCORE_Result grcore_context_port(
    GRCORE_Context * context, GRCORE_Port ** out_port) {
  if (context == NULL || out_port == NULL ||
      !grcore_context_owned_by_caller(context) || context->tearing_down) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Port * p;
  GRCORE_Result r = grcore_context_port_ensure(context, &p);
  if (r != GRCORE_OK) {
    return r;
  }
  *out_port = grcore_port_retain(p);
  return GRCORE_OK;
}

void grcore_context_port_detach(GRCORE_Context * context) {
  GRCORE_Port * p = context->port;
  if (p == NULL) {
    return;
  }
  /* The follow lock too: a post of a stop request holds it from before it
   * finds the context until it has woken the last follower, so the context
   * outlives that, and its port outlives a wake from its leader. */
  GRCORE_Group * g = context->group;
  GCU_MUTEX_LOCK(g->follow_mutex);
  pthread_mutex_lock(&p->mutex);
  p->context = NULL;
  pthread_mutex_unlock(&p->mutex);
  context->port = NULL;
  GCU_MUTEX_UNLOCK(g->follow_mutex);
  grcore_port_release(p);
}

GRCORE_Port * grcore_port_retain(GRCORE_Port * port) {
  if (port != NULL) {
    __atomic_add_fetch(&port->refs, 1, __ATOMIC_RELAXED);
  }
  return port;
}

void grcore_port_release(GRCORE_Port * port) {
  if (port == NULL) {
    return;
  }
  if (__atomic_sub_fetch(&port->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    port_free(port);
  }
}

/* Sets or clears one bit of the overflow set. The port's mutex is held. */
static GRCORE_Result overflow_set_bit(
    GRCORE_Port * p, GRCORE_RequestKind kind) {
  size_t index = kind - GRCORE_REQUEST_WORD_KINDS;
  size_t word = index / 64;
  if (word >= p->overflow_words) {
    const GRCORE_Allocator * a = &p->group->counting.allocator;
    size_t words = word + 1;
    uint64_t * grown =
        a->realloc_fn(a->ctx, p->overflow, words * sizeof *grown);
    if (grown == NULL) {
      return GRCORE_ERR_OOM;
    }
    memset(grown + p->overflow_words, 0,
        (words - p->overflow_words) * sizeof *grown);
    p->overflow = grown;
    p->overflow_words = words;
  }
  uint64_t bit = UINT64_C(1) << (index % 64);
  if ((p->overflow[word] & bit) == 0) {
    p->overflow[word] |= bit;
    p->overflow_set++;
  }
  return GRCORE_OK;
}

static bool overflow_test(const GRCORE_Port * p, GRCORE_RequestKind kind) {
  size_t index = kind - GRCORE_REQUEST_WORD_KINDS;
  size_t word = index / 64;
  return word < p->overflow_words &&
      (p->overflow[word] & (UINT64_C(1) << (index % 64))) != 0;
}

/* Whether a follower receives `kind`. The group's follow lock is then taken
 * before the port's mutex (group_internal.h). */
static bool followed(GRCORE_RequestKind kind) {
  return kind < GRCORE_REQUEST_WORD_KINDS && (WORD_BIT(kind) & FOLLOWED_BITS) != 0;
}

/* Sets `bits` (stop requests only) on every follower of `context`, and wakes
 * those that block. The follow lock is held, and no port's mutex. */
static void mirror_locked(GRCORE_Context * context, uint64_t bits) {
  for (size_t i = 0; i < context->follower_count; i++) {
    GRCORE_Context * f = context->followers[i];
    uint64_t mirrored = grcore_context_replaying(f)
        ? bits & WORD_BIT(GRCORE_REQUEST_TERMINATE)
        : bits;
    if (mirrored == 0) {
      continue;
    }
    __atomic_fetch_or(&f->request_word, mirrored, __ATOMIC_RELEASE);
    if (f->port != NULL) {
      /* Under its mutex: a follower that tested its word before the line above
       * is by now asleep, or has not yet let the mutex go to sleep. */
      pthread_mutex_lock(&f->port->mutex);
      pthread_cond_broadcast(&f->port->cond);
      pthread_mutex_unlock(&f->port->mutex);
    }
  }
}

/* A post, with the port's mutex held. `*out_posted` is the context whose
 * followers are to receive the request too, for the caller to pass to
 * mirror_locked once it has let the mutex go; NULL when nothing was set. */
static GRCORE_Result post_locked(
    GRCORE_Port * port, GRCORE_RequestKind kind, GRCORE_Context ** out_posted) {
  *out_posted = NULL;
  GRCORE_Context * context = port->context;
  if (context == NULL || !kind_defined(context, kind)) {
    return GRCORE_ERR_INVALID;
  }
  if (kind != GRCORE_REQUEST_TERMINATE && grcore_context_replaying(context)) {
    /* A replay takes its requests from the log (recorder.c); a terminate is
     * still honoured, because a run must always be stoppable. */
    return GRCORE_OK;
  }
  uint64_t bit;
  if (kind < GRCORE_REQUEST_WORD_KINDS) {
    bit = WORD_BIT(kind);
  } else {
    GRCORE_Result r = overflow_set_bit(port, kind);
    if (r != GRCORE_OK) {
      return r;
    }
    bit = OVERFLOW_SIGNAL;
  }
  /* Release: what the poster wrote before posting is visible to a poll that
   * sees the bit. */
  __atomic_fetch_or(&context->request_word, bit, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&port->cond);
  *out_posted = context;
  return GRCORE_OK;
}

GRCORE_Result grcore_port_post(GRCORE_Port * port, GRCORE_RequestKind kind) {
  if (port == NULL || kind == GRCORE_REQUEST_FUEL ||
      kind == GRCORE_REQUEST_MEMORY) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Group * g = port->group;
  GRCORE_Context * posted;
  bool stop = followed(kind);
  if (stop) {
    GCU_MUTEX_LOCK(g->follow_mutex);
  }
  pthread_mutex_lock(&port->mutex);
  GRCORE_Result r = post_locked(port, kind, &posted);
  pthread_mutex_unlock(&port->mutex);
  if (stop) {
    if (posted != NULL) {
      mirror_locked(posted, WORD_BIT(kind));
    }
    GCU_MUTEX_UNLOCK(g->follow_mutex);
  }
  return r;
}

void grcore_port_wait_wake(GRCORE_Port * port, const GRCORE_WaitNode * node) {
  pthread_mutex_lock(&port->mutex);
  pthread_cond_broadcast(&port->cond);
  pthread_mutex_unlock(&port->mutex);
  grcore_wait_point(GRCORE_WAIT_POINT_SIGNALLED, node);
}

void grcore_port_wait_resolve(GRCORE_Port * port, GRCORE_WaitNode * node) {
  /* Read now: once the port's mutex is let go the owner may take the node and
   * free it, and may let the port go. */
  GRCORE_Group * g = port->group;
  GRCORE_RequestKind kind = node->kind;
  GRCORE_Context * posted;
  bool stop = followed(kind);
  if (stop) {
    GCU_MUTEX_LOCK(g->follow_mutex);
  }
  pthread_mutex_lock(&port->mutex);
  node->rnext = NULL;
  if (port->resolved_tail != NULL) {
    port->resolved_tail->rnext = node;
  } else {
    port->resolved_head = node;
  }
  port->resolved_tail = node;
  /* The kind was checked when the wait was queued, and kinds are never
   * undefined; the one failure left is the overflow words' growth. The token
   * is in the list all the same, and the next request of any kind that
   * makes the engine look finds it. */
  (void)post_locked(port, kind, &posted);
  pthread_cond_broadcast(&port->cond);
  pthread_mutex_unlock(&port->mutex);
  if (stop) {
    if (posted != NULL) {
      mirror_locked(posted, WORD_BIT(kind));
    }
    GCU_MUTEX_UNLOCK(g->follow_mutex);
  }
}

GRCORE_WaitNode * grcore_port_wait_take(GRCORE_Port * port) {
  pthread_mutex_lock(&port->mutex);
  GRCORE_WaitNode * n = port->resolved_head;
  if (n != NULL) {
    port->resolved_head = n->rnext;
    if (port->resolved_head == NULL) {
      port->resolved_tail = NULL;
    }
    n->rnext = NULL;
  }
  pthread_mutex_unlock(&port->mutex);
  return n;
}

void grcore_port_wait_node(GRCORE_Port * port, const GRCORE_Context * context,
    const GRCORE_WaitNode * node, uint64_t timeout_ns) {
  uint64_t deadline = grcore_deadline(timeout_ns);
  uint64_t left;
  pthread_mutex_lock(&port->mutex);
  while (__atomic_load_n(&context->request_word, __ATOMIC_ACQUIRE) == 0 &&
      __atomic_load_n(&node->state, __ATOMIC_ACQUIRE) == GRCORE_WAIT_NODE_QUEUED &&
      (left = grcore_deadline_left(deadline)) != 0) {
    /* However the sleep ends, only the deadline above ends the wait as timed
     * out, and until it does the node keeps its place in the queue: a wait
     * that gave the place up early would lose a notify sent before the engine
     * could wait again. */
    grcore_wait_point(GRCORE_WAIT_POINT_SLEEP, node);
    grcore_cond_sleep(&port->cond, &port->mutex, left);
  }
  pthread_mutex_unlock(&port->mutex);
  grcore_wait_point(GRCORE_WAIT_POINT_LEFT, node);
}

bool grcore_context_request_pending(
    const GRCORE_Context * context, GRCORE_RequestKind kind) {
  if (context == NULL || !kind_defined(context, kind)) {
    return false;
  }
  if (kind < GRCORE_REQUEST_WORD_KINDS) {
    return (__atomic_load_n(&context->request_word, __ATOMIC_ACQUIRE) &
               WORD_BIT(kind)) != 0;
  }
  GRCORE_Port * p = context->port;
  if (p == NULL) {
    return false;
  }
  pthread_mutex_lock(&p->mutex);
  bool pending = overflow_test(p, kind);
  pthread_mutex_unlock(&p->mutex);
  return pending;
}

void grcore_context_snapshot_requests(GRCORE_Context * context) {
  uint64_t word = __atomic_load_n(&context->request_word, __ATOMIC_ACQUIRE);
  context->poll_word = word;
  if (context->poll_overflow_words == 0) {
    return;
  }
  GRCORE_Port * p = context->port;
  if ((word & OVERFLOW_SIGNAL) == 0 || p == NULL) {
    memset(context->poll_overflow, 0,
        context->poll_overflow_words * sizeof *context->poll_overflow);
    return;
  }
  pthread_mutex_lock(&p->mutex);
  size_t n = p->overflow_words < context->poll_overflow_words
      ? p->overflow_words
      : context->poll_overflow_words;
  memcpy(context->poll_overflow, p->overflow, n * sizeof *p->overflow);
  memset(context->poll_overflow + n, 0,
      (context->poll_overflow_words - n) * sizeof *p->overflow);
  pthread_mutex_unlock(&p->mutex);
}

bool grcore_context_snapshot_pending(
    const GRCORE_Context * context, GRCORE_RequestKind kind) {
  if (context == NULL || !kind_defined(context, kind)) {
    return false;
  }
  if (kind < GRCORE_REQUEST_WORD_KINDS) {
    return (context->poll_word & WORD_BIT(kind)) != 0;
  }
  size_t index = kind - GRCORE_REQUEST_WORD_KINDS;
  return index / 64 < context->poll_overflow_words &&
      (context->poll_overflow[index / 64] &
          (UINT64_C(1) << (index % 64))) != 0;
}

GRCORE_Result grcore_context_clear_request(
    GRCORE_Context * context, GRCORE_RequestKind kind) {
  if (context == NULL || !grcore_context_owned_by_caller(context) ||
      kind == GRCORE_REQUEST_TERMINATE || kind == GRCORE_REQUEST_FUEL ||
      kind == GRCORE_REQUEST_MEMORY || !kind_defined(context, kind)) {
    return GRCORE_ERR_INVALID;
  }
  if (kind < GRCORE_REQUEST_WORD_KINDS) {
    __atomic_fetch_and(&context->request_word, ~WORD_BIT(kind),
        __ATOMIC_ACQ_REL);
    return GRCORE_OK;
  }
  GRCORE_Port * p = context->port;
  if (p == NULL) {
    return GRCORE_OK;
  }
  pthread_mutex_lock(&p->mutex);
  if (overflow_test(p, kind)) {
    size_t index = kind - GRCORE_REQUEST_WORD_KINDS;
    p->overflow[index / 64] &= ~(UINT64_C(1) << (index % 64));
    if (--p->overflow_set == 0) {
      __atomic_fetch_and(&context->request_word, ~OVERFLOW_SIGNAL,
          __ATOMIC_ACQ_REL);
    }
  }
  pthread_mutex_unlock(&p->mutex);
  return GRCORE_OK;
}

GRCORE_Result grcore_context_terminate(GRCORE_Context * context) {
  if (context == NULL || !grcore_context_owned_by_caller(context) ||
      context->tearing_down) {
    return GRCORE_ERR_INVALID;
  }
  __atomic_fetch_or(&context->request_word, WORD_BIT(GRCORE_REQUEST_TERMINATE),
      __ATOMIC_RELEASE);
  GCU_MUTEX_LOCK(context->group->follow_mutex);
  mirror_locked(context, WORD_BIT(GRCORE_REQUEST_TERMINATE));
  GCU_MUTEX_UNLOCK(context->group->follow_mutex);
  return GRCORE_OK;
}

/* ------------------------------------------------------------------------- */
/* Following                                                                 */
/* ------------------------------------------------------------------------- */

void grcore_context_follow_sync(GRCORE_Context * context) {
  if (context->leader == NULL) {
    /* Read without the lock: only this context's owner sets its leader, and
     * that is the calling thread. */
    return;
  }
  GRCORE_Group * g = context->group;
  GCU_MUTEX_LOCK(g->follow_mutex);
  if (context->leader != NULL) {
    uint64_t bits = __atomic_load_n(&context->leader->request_word, __ATOMIC_ACQUIRE) &
        FOLLOWED_BITS;
    if (grcore_context_replaying(context)) {
      bits &= WORD_BIT(GRCORE_REQUEST_TERMINATE);
    }
    if (bits != 0) {
      __atomic_fetch_or(&context->request_word, bits, __ATOMIC_RELEASE);
    }
  }
  GCU_MUTEX_UNLOCK(g->follow_mutex);
}

/* Under the follow lock. */
static void follower_remove(GRCORE_Context * leader, GRCORE_Context * follower) {
  for (size_t i = 0; i < leader->follower_count; i++) {
    if (leader->followers[i] == follower) {
      leader->followers[i] = leader->followers[--leader->follower_count];
      return;
    }
  }
}

GRCORE_Result grcore_context_follow(GRCORE_Context * follower, GRCORE_Context * leader) {
  if (follower == NULL || !grcore_context_owned_by_caller(follower) ||
      follower->tearing_down || follower == leader ||
      (leader != NULL && (!grcore_context_owned_by_caller(leader) ||
          leader->tearing_down || leader->group != follower->group))) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Group * g = follower->group;
  const GRCORE_Allocator * a = g->allocator;
  GCU_MUTEX_LOCK(g->follow_mutex);
  if (leader != NULL && follower->leader != leader &&
      leader->follower_count == leader->follower_capacity) {
    size_t capacity = leader->follower_capacity ? leader->follower_capacity * 2 : 2;
    GRCORE_Context ** grown = a->realloc_fn(a->ctx, leader->followers,
        capacity * sizeof *grown);
    if (grown == NULL) {
      GCU_MUTEX_UNLOCK(g->follow_mutex);
      return GRCORE_ERR_OOM;
    }
    leader->followers = grown;
    leader->follower_capacity = capacity;
  }
  if (follower->leader != leader) {
    if (follower->leader != NULL) {
      follower_remove(follower->leader, follower);
    }
    if (leader != NULL) {
      leader->followers[leader->follower_count++] = follower;
    }
    follower->leader = leader;
  }
  GCU_MUTEX_UNLOCK(g->follow_mutex);
  return GRCORE_OK;
}

void grcore_context_follow_detach(GRCORE_Context * context) {
  GRCORE_Group * g = context->group;
  GCU_MUTEX_LOCK(g->follow_mutex);
  if (context->leader != NULL) {
    follower_remove(context->leader, context);
    context->leader = NULL;
  }
  for (size_t i = 0; i < context->follower_count; i++) {
    context->followers[i]->leader = NULL;
  }
  GRCORE_Context ** followers = context->followers;
  context->followers = NULL;
  context->follower_count = 0;
  context->follower_capacity = 0;
  GCU_MUTEX_UNLOCK(g->follow_mutex);
  g->allocator->free_fn(g->allocator->ctx, followers);
}

void grcore_context_clear_terminate(GRCORE_Context * context) {
  __atomic_fetch_and(&context->request_word,
      ~WORD_BIT(GRCORE_REQUEST_TERMINATE), __ATOMIC_ACQ_REL);
}

void grcore_context_clear_edge_requests(
    GRCORE_Context * context, bool time, bool interrupt) {
  uint64_t mask = (time ? WORD_BIT(GRCORE_REQUEST_TIME) : 0) |
      (interrupt ? WORD_BIT(GRCORE_REQUEST_INTERRUPT) : 0);
  if (mask != 0) {
    __atomic_fetch_and(&context->request_word, ~mask, __ATOMIC_ACQ_REL);
  }
}

bool grcore_port_wait(
    GRCORE_Port * port, const GRCORE_Context * context, uint64_t timeout_ns) {
  uint64_t deadline = grcore_deadline(timeout_ns);
  uint64_t left;
  pthread_mutex_lock(&port->mutex);
  while (__atomic_load_n(&context->request_word, __ATOMIC_ACQUIRE) == 0 &&
      (left = grcore_deadline_left(deadline)) != 0) {
    grcore_cond_sleep(&port->cond, &port->mutex, left);
  }
  bool woken =
      __atomic_load_n(&context->request_word, __ATOMIC_ACQUIRE) != 0;
  pthread_mutex_unlock(&port->mutex);
  return woken;
}

/* The key that votes for `kind`: a core key, or the key the kind was defined
 * for. */
static const GRCORE_Key * kind_key(
    const GRCORE_Context * context, GRCORE_RequestKind kind) {
  return kind < GRCORE_REQUEST_FIRST_KEYED
      ? grcore_core_key(kind)
      : grcore_context_request_kind_key(context, kind);
}

static bool voted(const GRCORE_Context * context, const GRCORE_Key * key) {
  for (size_t i = 0; key != NULL && i < context->verdict_key_count; i++) {
    if (context->verdict_keys[i] == key) {
      return true;
    }
  }
  return false;
}

void grcore_context_repost_verdict_requests(GRCORE_Context * context) {
  /* Fuel and memory are levels, recomputed from the budgets; terminate never
   * reaches here (it unwinds). Every other kind the poll saw is asked again
   * if its key voted. */
  uint64_t again = 0;
  for (GRCORE_RequestKind k = 0; k < GRCORE_REQUEST_WORD_KINDS; k++) {
    if (k == GRCORE_REQUEST_FUEL || k == GRCORE_REQUEST_MEMORY ||
        (context->poll_word & WORD_BIT(k)) == 0) {
      continue;
    }
    if (voted(context, kind_key(context, k))) {
      again |= WORD_BIT(k);
    }
  }
  if (again != 0) {
    __atomic_fetch_or(&context->request_word, again, __ATOMIC_RELEASE);
  }
  GRCORE_Port * p = context->port;
  if (p == NULL || (context->poll_word & OVERFLOW_SIGNAL) == 0) {
    return;
  }
  pthread_mutex_lock(&p->mutex);
  bool any = false;
  for (size_t w = 0; w < context->poll_overflow_words; w++) {
    for (unsigned b = 0; b < 64; b++) {
      if ((context->poll_overflow[w] & (UINT64_C(1) << b)) == 0) {
        continue;
      }
      GRCORE_RequestKind kind =
          (GRCORE_RequestKind)(GRCORE_REQUEST_WORD_KINDS + w * 64 + b);
      /* The port's words are at least the snapshot's (the bit was set
       * there), so setting it again allocates nothing. */
      if (voted(context, kind_key(context, kind)) &&
          overflow_set_bit(p, kind) == GRCORE_OK) {
        any = true;
      }
    }
  }
  if (any) {
    __atomic_fetch_or(&context->request_word, OVERFLOW_SIGNAL, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&p->mutex);
}

bool grcore_context_pause_deferred(const GRCORE_Context * context) {
  return context != NULL && context->pause_deferred;
}

void grcore_context_settle_overflow_signal(GRCORE_Context * context) {
  GRCORE_Port * p = context->port;
  if (p == NULL) {
    __atomic_fetch_and(&context->request_word, ~OVERFLOW_SIGNAL, __ATOMIC_ACQ_REL);
    return;
  }
  pthread_mutex_lock(&p->mutex);
  if (p->overflow_set == 0) {
    __atomic_fetch_and(&context->request_word, ~OVERFLOW_SIGNAL, __ATOMIC_ACQ_REL);
  }
  pthread_mutex_unlock(&p->mutex);
}

size_t grcore_context_overflow_live(
    const GRCORE_Context * context, uint64_t * out, size_t capacity) {
  GRCORE_Port * p = context->port;
  if (p == NULL) {
    return 0;
  }
  pthread_mutex_lock(&p->mutex);
  size_t n = p->overflow_words;
  while (n > 0 && p->overflow[n - 1] == 0) {
    n--;
  }
  if (out != NULL) {
    for (size_t i = 0; i < n && i < capacity; i++) {
      out[i] = p->overflow[i];
    }
  }
  pthread_mutex_unlock(&p->mutex);
  return n;
}

GRCORE_Result grcore_context_overflow_raise(
    GRCORE_Context * context, const uint64_t * words, size_t count) {
  bool any = false;
  for (size_t i = 0; i < count; i++) {
    any = any || words[i] != 0;
  }
  if (!any) {
    return GRCORE_OK;
  }
  GRCORE_Port * p = NULL;
  GRCORE_Result r = grcore_context_port_ensure(context, &p);
  if (r != GRCORE_OK) {
    return r;
  }
  pthread_mutex_lock(&p->mutex);
  for (size_t i = 0; i < count && r == GRCORE_OK; i++) {
    for (unsigned b = 0; b < 64 && r == GRCORE_OK; b++) {
      if ((words[i] >> b) & 1) {
        r = overflow_set_bit(p, (GRCORE_RequestKind)(GRCORE_REQUEST_WORD_KINDS + i * 64 + b));
      }
    }
  }
  if (r == GRCORE_OK) {
    __atomic_fetch_or(&context->request_word, OVERFLOW_SIGNAL, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&p->mutex);
  return r;
}
