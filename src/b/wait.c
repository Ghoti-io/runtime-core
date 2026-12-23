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
 * @file wait.c
 *
 * The wait table (b/wait.h, RC-12): blocking and asynchronous waits on a
 * region's word, and their record and replay. The queues and the notify are
 * the region's (region.c), the blocking and the resolved list the port's
 * (request.c); this file is the context's side.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"
#include "group_internal.h"
#include "wait_internal.h"

#include <ghoti.io/runtime-core/b/recorder.h>
#include <ghoti.io/runtime-core/b/wait.h>

#include <string.h>

/* The key a recording logs each answer under: an engine record of core's
 * own (recorder.c), so the log's format is unchanged. */
static const GRCORE_Key wait_key = GRCORE_KEY_INIT("grcore.wait", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, NULL, NULL, NULL, NULL, NULL, NULL);

enum {
  OP_WAIT = 1,
  OP_CONTINUE,
  OP_NOTIFY,
  OP_ASYNC,
  OP_TAKE,
  OP_CANCEL
};

#define ANSWER_SIZE 17

/* An answer: the operation, then two values, little-endian. */
static void put_answer(unsigned char * p, uint8_t op, uint64_t a, uint64_t b) {
  p[0] = op;
  for (int i = 0; i < 8; i++) {
    p[1 + i] = (unsigned char)(a >> (8 * i));
    p[9 + i] = (unsigned char)(b >> (8 * i));
  }
}

static uint64_t get_u64(const unsigned char * p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static bool recording(const GRCORE_Context * c) {
  return grcore_context_recorder_mode(c) == GRCORE_RECORDER_RECORD;
}

static bool replaying(const GRCORE_Context * c) {
  return grcore_context_recorder_mode(c) == GRCORE_RECORDER_REPLAY;
}

/* Logs what a call answered. A recording that has ended (b/recorder.h) is
 * the host's to read; the call's answer stands. */
static void log_answer(GRCORE_Context * c, uint8_t op, uint64_t a, uint64_t b) {
  unsigned char bytes[ANSWER_SIZE];
  put_answer(bytes, op, a, b);
  (void)grcore_record_engine(c, &wait_key, bytes, sizeof bytes);
}

/* The logged answer to `op`, or a divergence (::GRCORE_ERR_CORRUPT). */
static GRCORE_Result replay_answer(GRCORE_Context * c, uint8_t op, uint64_t * a, uint64_t * b) {
  const void * bytes = NULL;
  size_t size = 0;
  GRCORE_Result r = grcore_replay_engine(c, &wait_key, &bytes, &size);
  if (r != GRCORE_OK) {
    return r;
  }
  const unsigned char * p = bytes;
  if (size != ANSWER_SIZE || p[0] != op) {
    grcore_replay_diverge(c, "a wait operation was answered where the log has another");
    return GRCORE_ERR_CORRUPT;
  }
  *a = get_u64(p + 1);
  *b = get_u64(p + 9);
  return GRCORE_OK;
}

static bool owned_running(const GRCORE_Context * c) {
  return c != NULL && grcore_context_owned_by_caller(c) && !c->tearing_down &&
      c->config == GRCORE_CONFIG_RUNNING;
}

static bool attached(const GRCORE_Context * c, const GRCORE_Region * region) {
  for (size_t i = 0; i < c->nregions; i++) {
    if (c->regions[i] == region) {
      return true;
    }
  }
  return false;
}

static bool word_ok(size_t offset, size_t width) {
  return (width == 4 || width == 8) && offset % width == 0;
}

/* Ends a wait whose node a notify has marked. The notify still reads the node
 * and wakes its port after the mark, holding the region's mutex, and this
 * thread may have seen the mark without being woken (a timeout or a request
 * woke it, or it had not slept). So it takes that mutex once before it lets
 * the node be used again, or the context and its port be destroyed. */
static void finish_notified(GRCORE_WaitNode * n) {
  (void)grcore_region_wait_dequeue(n->region, n); /* not queued: only the mutex */
  n->state = GRCORE_WAIT_NODE_IDLE;
}

/* Blocks on the queued node until a notify, a request or the timeout, and
 * says which. The context is parked meanwhile. */
GRCORE_WaitHook grcore_wait_test_hook = NULL;

static GRCORE_WaitOutcome block(GRCORE_Context * c, uint64_t timeout_ns) {
  GRCORE_WaitNode * n = &c->wait_node;
  /* A derived bit left stale would end the wait at once, as
   * grcore_context_wait says. */
  grcore_context_refresh_derived(c);
  grcore_context_park(c);
  grcore_port_wait_node(c->port, c, n, timeout_ns);
  grcore_context_unpark(c);
  if (__atomic_load_n(&n->state, __ATOMIC_ACQUIRE) == GRCORE_WAIT_NODE_NOTIFIED) {
    finish_notified(n);
    c->wait_interrupted = false;
    return GRCORE_WAIT_OK;
  }
  if (__atomic_load_n(&c->request_word, __ATOMIC_ACQUIRE) != 0) {
    c->wait_interrupted = true; /* still queued, and still counted */
    return GRCORE_WAIT_REQUEST;
  }
  c->wait_interrupted = false;
  grcore_wait_point(GRCORE_WAIT_POINT_TIMED_OUT, n);
  if (grcore_region_wait_dequeue(n->region, n)) {
    return GRCORE_WAIT_TIMED_OUT;
  }
  /* A notify took it between the timeout and the dequeue: it counted us. */
  n->state = GRCORE_WAIT_NODE_IDLE;
  return GRCORE_WAIT_OK;
}

GRCORE_Result grcore_wait(GRCORE_Context * context, GRCORE_Region * region,
    size_t offset, size_t width, uint64_t expected, uint64_t timeout_ns,
    GRCORE_WaitOutcome * out_outcome) {
  if (!owned_running(context) || region == NULL || out_outcome == NULL ||
      (context->capabilities & GRCORE_CAPABILITY_BLOCK) == 0 ||
      context->wait_interrupted || !attached(context, region) ||
      !word_ok(offset, width)) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    GRCORE_Result r = replay_answer(context, OP_WAIT, &a, &b);
    if (r != GRCORE_OK) {
      return r;
    }
    context->wait_interrupted = a == GRCORE_WAIT_REQUEST;
    *out_outcome = (GRCORE_WaitOutcome)a;
    return GRCORE_OK;
  }
  GRCORE_Port * port;
  GRCORE_Result r = grcore_context_port_ensure(context, &port);
  if (r != GRCORE_OK) {
    return r;
  }
  GRCORE_WaitNode * n = &context->wait_node;
  memset(n, 0, sizeof *n);
  n->region = region;
  n->offset = offset;
  n->port = port;
  bool equal = false;
  r = grcore_region_wait_enqueue(region, n, width, expected, &equal);
  if (r != GRCORE_OK) {
    return r;
  }
  GRCORE_WaitOutcome outcome = equal ? block(context, timeout_ns) : GRCORE_WAIT_NOT_EQUAL;
  if (recording(context)) {
    log_answer(context, OP_WAIT, outcome, 0);
  }
  *out_outcome = outcome;
  return GRCORE_OK;
}

GRCORE_Result grcore_wait_continue(GRCORE_Context * context,
    uint64_t timeout_ns, GRCORE_WaitOutcome * out_outcome) {
  if (!owned_running(context) || out_outcome == NULL || !context->wait_interrupted) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    GRCORE_Result r = replay_answer(context, OP_CONTINUE, &a, &b);
    if (r != GRCORE_OK) {
      return r;
    }
    context->wait_interrupted = a == GRCORE_WAIT_REQUEST;
    *out_outcome = (GRCORE_WaitOutcome)a;
    return GRCORE_OK;
  }
  GRCORE_WaitNode * n = &context->wait_node;
  GRCORE_WaitOutcome outcome;
  if (__atomic_load_n(&n->state, __ATOMIC_ACQUIRE) == GRCORE_WAIT_NODE_NOTIFIED) {
    finish_notified(n);
    context->wait_interrupted = false;
    outcome = GRCORE_WAIT_OK; /* notified while the engine was away */
  } else {
    outcome = block(context, timeout_ns);
  }
  if (recording(context)) {
    log_answer(context, OP_CONTINUE, outcome, 0);
  }
  *out_outcome = outcome;
  return GRCORE_OK;
}

/* Takes the blocking wait off its queue, whatever state it is in. */
static void abandon(GRCORE_Context * c) {
  GRCORE_WaitNode * n = &c->wait_node;
  if (c->wait_interrupted) {
    if (!grcore_region_wait_dequeue(n->region, n)) {
      n->state = GRCORE_WAIT_NODE_IDLE; /* notified: nothing queued */
    }
    c->wait_interrupted = false;
  }
}

GRCORE_Result grcore_wait_abandon(GRCORE_Context * context) {
  if (context == NULL || !grcore_context_owned_by_caller(context)) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    context->wait_interrupted = false; /* nothing was queued */
    return GRCORE_OK;
  }
  abandon(context);
  return GRCORE_OK;
}

GRCORE_Result grcore_wait_notify(GRCORE_Context * context,
    GRCORE_Region * region, size_t offset, size_t count, size_t * out_woken) {
  if (!owned_running(context) || region == NULL || out_woken == NULL ||
      !attached(context, region) || offset >= grcore_region_length(region)) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    GRCORE_Result r = replay_answer(context, OP_NOTIFY, &a, &b);
    if (r == GRCORE_OK) {
      *out_woken = (size_t)a;
    }
    return r;
  }
  size_t woken = 0;
  grcore_region_wait_notify(region, offset, count, context->port, &woken);
  if (recording(context)) {
    log_answer(context, OP_NOTIFY, woken, 0);
  }
  *out_woken = woken;
  return GRCORE_OK;
}

void grcore_wait_node_free(GRCORE_Group * group, GRCORE_WaitNode * node) {
  grcore_region_release(node->region);
  const GRCORE_Allocator * a = &group->counting.allocator;
  a->free_fn(a->ctx, node);
}

/* Takes an asynchronous node off the context's list. */
static void unown(GRCORE_Context * c, GRCORE_WaitNode * n) {
  if (n->oprev != NULL) {
    n->oprev->onext = n->onext;
  } else {
    c->wait_async_head = n->onext;
  }
  if (n->onext != NULL) {
    n->onext->oprev = n->oprev;
  }
  n->oprev = NULL;
  n->onext = NULL;
}

GRCORE_Result grcore_wait_async(GRCORE_Context * context, GRCORE_Region * region,
    size_t offset, size_t width, uint64_t expected, GRCORE_RequestKind kind,
    GRCORE_WaitOutcome * out_outcome, uint64_t * out_token) {
  if (!owned_running(context) || region == NULL || out_outcome == NULL ||
      out_token == NULL || !attached(context, region) || !word_ok(offset, width) ||
      kind == GRCORE_REQUEST_FUEL || kind == GRCORE_REQUEST_MEMORY ||
      (kind >= GRCORE_REQUEST_FIRST_KEYED &&
          kind - GRCORE_REQUEST_FIRST_KEYED >=
              __atomic_load_n(&context->kind_count, __ATOMIC_ACQUIRE))) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    GRCORE_Result r = replay_answer(context, OP_ASYNC, &a, &b);
    if (r != GRCORE_OK) {
      return r;
    }
    *out_outcome = (GRCORE_WaitOutcome)a;
    *out_token = b;
    return GRCORE_OK;
  }
  GRCORE_Port * port;
  GRCORE_Result r = grcore_context_port_ensure(context, &port);
  if (r != GRCORE_OK) {
    return r;
  }
  const GRCORE_Allocator * alloc = &context->group->counting.allocator;
  GRCORE_WaitNode * n = alloc->calloc_fn(alloc->ctx, 1, sizeof *n);
  if (n == NULL) {
    return GRCORE_ERR_OOM;
  }
  n->region = region;
  n->offset = offset;
  n->port = port;
  n->async = true;
  n->kind = kind;
  (void)grcore_region_retain(region);
  bool equal = false;
  r = grcore_region_wait_enqueue(region, n, width, expected, &equal);
  if (r != GRCORE_OK || !equal) {
    grcore_wait_node_free(context->group, n);
    if (r != GRCORE_OK) {
      return r;
    }
    *out_outcome = GRCORE_WAIT_NOT_EQUAL;
    *out_token = 0;
  } else {
    n->token = ++context->wait_tokens;
    n->onext = context->wait_async_head;
    if (n->onext != NULL) {
      n->onext->oprev = n;
    }
    context->wait_async_head = n;
    *out_outcome = GRCORE_WAIT_OK;
    *out_token = n->token;
  }
  if (recording(context)) {
    log_answer(context, OP_ASYNC, *out_outcome, *out_token);
  }
  return GRCORE_OK;
}

bool grcore_wait_async_take(GRCORE_Context * context, uint64_t * out_token) {
  bool own;
  return grcore_wait_async_take_from(context, out_token, &own);
}

/* The first value of a take's logged answer. */
#define TAKEN UINT64_C(1)
#define TAKEN_OWN UINT64_C(2) /* with TAKEN: by the context's own notify */

bool grcore_wait_async_take_from(
    GRCORE_Context * context, uint64_t * out_token, bool * out_own) {
  if (!owned_running(context) || out_token == NULL || out_own == NULL) {
    return false;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    if (replay_answer(context, OP_TAKE, &a, &b) != GRCORE_OK || a == 0) {
      return false;
    }
    *out_token = b;
    *out_own = (a & TAKEN_OWN) != 0;
    return true;
  }
  GRCORE_WaitNode * n = context->port == NULL ? NULL : grcore_port_wait_take(context->port);
  uint64_t taken = 0;
  uint64_t token = 0;
  if (n != NULL) {
    taken = TAKEN | (n->own ? TAKEN_OWN : 0);
    token = n->token;
    unown(context, n);
    grcore_wait_node_free(context->group, n);
    *out_token = token;
    *out_own = (taken & TAKEN_OWN) != 0;
  }
  if (recording(context)) {
    log_answer(context, OP_TAKE, taken, token);
  }
  return taken != 0;
}

GRCORE_Result grcore_wait_async_cancel(
    GRCORE_Context * context, uint64_t token, bool * out_notified) {
  if (!owned_running(context) || out_notified == NULL) {
    return GRCORE_ERR_INVALID;
  }
  if (replaying(context)) {
    uint64_t a = 0;
    uint64_t b = 0;
    GRCORE_Result r = replay_answer(context, OP_CANCEL, &a, &b);
    if (r != GRCORE_OK) {
      return r;
    }
    if (a != GRCORE_OK) {
      return GRCORE_ERR_INVALID;
    }
    *out_notified = b != 0;
    return GRCORE_OK;
  }
  GRCORE_WaitNode * n = context->wait_async_head;
  while (n != NULL && n->token != token) {
    n = n->onext;
  }
  GRCORE_Result result = GRCORE_OK;
  bool notified = false;
  if (n == NULL) {
    result = GRCORE_ERR_INVALID;
  } else if (grcore_region_wait_dequeue(n->region, n)) {
    unown(context, n);
    grcore_wait_node_free(context->group, n);
  } else {
    notified = true; /* resolved: it stays, to be taken */
  }
  if (recording(context)) {
    log_answer(context, OP_CANCEL, (uint64_t)result, notified);
  }
  if (result == GRCORE_OK) {
    *out_notified = notified;
  }
  return result;
}

void grcore_wait_end_run(GRCORE_Context * context) {
  if (!replaying(context)) {
    abandon(context);
  }
  context->wait_interrupted = false;
}

void grcore_wait_teardown(GRCORE_Context * context) {
  grcore_wait_end_run(context);
  GRCORE_WaitNode * n = context->wait_async_head;
  while (n != NULL) {
    GRCORE_WaitNode * next = n->onext;
    if (grcore_region_wait_dequeue(n->region, n)) {
      grcore_wait_node_free(context->group, n);
    }
    /* A notified one is the port's: on its resolved list, or about to be. */
    n = next;
  }
  context->wait_async_head = NULL;
}

bool grcore_wait_outstanding(const GRCORE_Context * context) {
  return context->wait_interrupted || context->wait_async_head != NULL;
}

bool grcore_wait_on_region(const GRCORE_Context * context, const GRCORE_Region * region) {
  return context->wait_interrupted && !grcore_context_replaying(context) &&
      context->wait_node.region == region;
}
