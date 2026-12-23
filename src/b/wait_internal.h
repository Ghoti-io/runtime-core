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
 * @file wait_internal.h
 *
 * The wait table's node and the hooks the region, the port and the context
 * give it (wait.c, b/wait.h).
 *
 * A node is in at most three places, each under its own guard:
 * - its region's queue, under the region's mutex: a ring of the waiters at one
 *   offset, oldest first (`qprev`, `qnext`), whose oldest is in the region's
 *   index of offsets (`at`);
 * - its port's resolved list (`rnext`), under the port's mutex, once an
 *   asynchronous node is notified;
 * - its context's index of asynchronous waits by token (`by_token`), owner
 *   thread only.
 *
 * `state` is written under the region's mutex and read without it (with
 * acquire) by a waiter blocked on its port's condition, which a notify
 * broadcasts after the write.
 *
 * Lock order: a region's mutex, then the group's follow lock (when the
 * request a notify posts is one that followers receive), then a port's.
 * Nothing takes them in any other order.
 */

#ifndef GHOTI_IO_GRCORE_SRC_B_WAIT_INTERNAL_H
#define GHOTI_IO_GRCORE_SRC_B_WAIT_INTERNAL_H

#include <ghoti.io/runtime-core/macros.h>
#include <ghoti.io/runtime-core/b/wait.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GRCORE_WAIT_NODE_IDLE = 0, ///< In no queue.
  GRCORE_WAIT_NODE_QUEUED,   ///< In its region's queue.
  GRCORE_WAIT_NODE_NOTIFIED  ///< Taken off the queue by a notify.
};

struct GRCORE_WaitNode;

/** A node's place in a ::GRCORE_WaitIndex. */
typedef struct GRCORE_WaitLink {
  struct GRCORE_WaitLink * parent; ///< NULL at the root.
  struct GRCORE_WaitLink * child[2];
  uint64_t key;
  struct GRCORE_WaitNode * node; ///< The node this is part of.
} GRCORE_WaitLink;

/**
 * Nodes found by a 64-bit key (wait_index.c): a digital search tree, whose
 * link at depth d has the same lowest d bits as every link below it. A walk is
 * therefore at most 64 links long whatever the keys, with no rebalancing, and
 * the links are the nodes' own, so nothing here allocates or can fail.
 */
typedef struct GRCORE_WaitIndex {
  GRCORE_WaitLink * root;
} GRCORE_WaitIndex;

typedef struct GRCORE_WaitNode {
  /** The ring of its offset: the oldest's `qprev` is the newest. */
  struct GRCORE_WaitNode * qprev;
  struct GRCORE_WaitNode * qnext;
  bool oldest;        ///< Of its offset, so `at` is in the region's index.
  GRCORE_WaitLink at; ///< Keyed by the offset.
  GRCORE_Region * region;
  size_t offset;
  /** The context's port. Alive while the node is queued, because a context
   *  takes its nodes off every queue before it lets its port go. */
  struct GRCORE_Port * port;
  int state; ///< `__atomic` builtins.
  bool async;
  /** Whether the notify that took it was its own context's
   *  grcore_wait_notify. Written under the region's mutex before the mark,
   *  and read by the owner after it takes the node from its port. */
  bool own;
  GRCORE_RequestKind kind;
  uint64_t token;
  GRCORE_WaitLink by_token; ///< Keyed by the token.
  struct GRCORE_WaitNode * rnext;
} GRCORE_WaitNode;

/* wait_index.c */

/** The node with this key, or NULL. */
GRCORE_WaitNode * grcore_wait_index_find(const GRCORE_WaitIndex * index, uint64_t key);

/** Puts `link` in with `key`, or answers the node already there with it, and
 *  then nothing is changed but `link`'s own fields. NULL when it went in. */
GRCORE_WaitNode * grcore_wait_index_add(GRCORE_WaitIndex * index,
    GRCORE_WaitLink * link, GRCORE_WaitNode * node, uint64_t key);

/** Takes `link` out. It must be in. */
void grcore_wait_index_remove(GRCORE_WaitIndex * index, GRCORE_WaitLink * link);

/** Puts `link` where `old`, which must be in and has the same key, is. */
void grcore_wait_index_replace(
    GRCORE_WaitIndex * index, GRCORE_WaitLink * old, GRCORE_WaitLink * link);

/* region.c */

/**
 * Inside the region's critical section: whether the word holds `expected`
 * (read sequentially consistent), and if so, `node` is queued last.
 * ::GRCORE_ERR_INVALID when the word is outside the region's length.
 */
GRCORE_Result grcore_region_wait_enqueue(GRCORE_Region * region,
    GRCORE_WaitNode * node, size_t width, uint64_t expected, bool * out_equal);

/**
 * grcore_region_notify, for the context whose port is `from`, or for a host
 * (NULL). A context without a port has no waiter, so its notify is a host's.
 */
void grcore_region_wait_notify(GRCORE_Region * region, size_t offset,
    size_t count, const struct GRCORE_Port * from, size_t * out_woken);

/** Takes `node` off its queue if it is still on it; whether it was. */
bool grcore_region_wait_dequeue(GRCORE_Region * region, GRCORE_WaitNode * node);

/* request.c */

/**
 * Blocks on the port's condition until a request is pending on `context`,
 * `node` is no longer queued, or the timeout passes.
 */
void grcore_port_wait_node(struct GRCORE_Port * port,
    const GRCORE_Context * context, const GRCORE_WaitNode * node,
    uint64_t timeout_ns);

/** Wakes whoever blocks on the port, for `node`, which a notify has just
 *  taken. Called with the region's mutex held. */
void grcore_port_wait_wake(struct GRCORE_Port * port, const GRCORE_WaitNode * node);

/**
 * Appends a notified asynchronous node to the port's resolved list and posts
 * its kind to the context, if the context is still there. The port owns the
 * node from here, and frees it if nobody takes it. Called with the region's
 * mutex held.
 */
void grcore_port_wait_resolve(struct GRCORE_Port * port, GRCORE_WaitNode * node);

/** Takes the oldest resolved node, or NULL. */
GRCORE_WaitNode * grcore_port_wait_take(struct GRCORE_Port * port);

/** Frees an asynchronous node: its region reference and its memory. */
void grcore_wait_node_free(GRCORE_Group * group, GRCORE_WaitNode * node);

/* wait.c */

/** A run ended other than paused: its interrupted wait is given up. */
void grcore_wait_end_run(GRCORE_Context * context);

/** Before the context lets its port go: off every queue. */
void grcore_wait_teardown(GRCORE_Context * context);

/** Whether a wait or an asynchronous wait is outstanding (snapshot refuses). */
bool grcore_wait_outstanding(const GRCORE_Context * context);

/** Whether the context's interrupted wait is on `region` (detach refuses). */
bool grcore_wait_on_region(const GRCORE_Context * context, const GRCORE_Region * region);

/* The interleaving points (tests only). */

/**
 * The points where the wait table's correctness depends on the order of two
 * threads' steps. A test installs a hook to hold one thread at a point and
 * so force an order that a run would reach only by chance:
 *
 * - ::GRCORE_WAIT_POINT_CHECKED: an enqueue has compared the word, inside the
 *   region's critical section, and has not yet queued the node.
 * - ::GRCORE_WAIT_POINT_MARKED: a notify has marked a node it took, and has
 *   not yet signalled its port (the region's mutex held).
 * - ::GRCORE_WAIT_POINT_SIGNALLED: a notify has signalled the port of a
 *   blocking node it took (the port's mutex released, the region's held).
 * - ::GRCORE_WAIT_POINT_SLEEP: a blocking wait is about to sleep on its
 *   port's condition (the port's mutex held: the hook must not block).
 * - ::GRCORE_WAIT_POINT_LEFT: a blocking wait has stopped sleeping (no lock
 *   held).
 * - ::GRCORE_WAIT_POINT_TIMED_OUT: a blocking wait found itself neither
 *   notified nor requested and is about to take itself off the queue (no
 *   lock held).
 * - ::GRCORE_WAIT_POINT_VISITED: not an order but a count: a queue, a notify,
 *   a cancel or a take is looking at this node on its way to one, in an index
 *   or a ring (the lock of that structure held). A test adds them up to hold
 *   the cost of each operation to what it should be.
 */
typedef enum GRCORE_WaitPoint {
  GRCORE_WAIT_POINT_CHECKED,
  GRCORE_WAIT_POINT_MARKED,
  GRCORE_WAIT_POINT_SIGNALLED,
  GRCORE_WAIT_POINT_SLEEP,
  GRCORE_WAIT_POINT_LEFT,
  GRCORE_WAIT_POINT_TIMED_OUT,
  GRCORE_WAIT_POINT_VISITED,
} GRCORE_WaitPoint;

typedef void (*GRCORE_WaitHook)(GRCORE_WaitPoint point, const GRCORE_WaitNode * node);

/**
 * Null except in a test that sets it (with `__atomic` builtins), and never
 * exported: the library is built with hidden visibility, so only a program
 * linking the archive can reach it, as core's tests do. Each point costs one
 * load and an untaken branch.
 */
extern GRCORE_WaitHook grcore_wait_test_hook;

static inline void grcore_wait_point(GRCORE_WaitPoint point, const GRCORE_WaitNode * node) {
  GRCORE_WaitHook hook = __atomic_load_n(&grcore_wait_test_hook, __ATOMIC_ACQUIRE);
  if (hook != NULL) {
    hook(point, node);
  }
}

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_SRC_B_WAIT_INTERNAL_H
