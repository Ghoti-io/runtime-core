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
 * @file wait.h
 * @stability stable
 *
 * Waiting on a shared region's word, and notifying its waiters (RC-12): what
 * `Atomics.wait`, `Atomics.notify` and `Atomics.waitAsync` (ECMA-262 25.4)
 * and the wasm threads proposal's `memory.atomic.wait32`, `wait64` and
 * `notify` reduce to.
 *
 * **Where waiters live.** Each region keeps its waiters, oldest first at each
 * offset, under the region's own mutex. That mutex is the critical section the spec's
 * waiter list has: a wait reads the word and enqueues inside it, and a
 * notify dequeues inside it, so a store and a notify that land between the
 * read and the enqueue still wake the waiter.
 *
 * **What it costs.** A notify's cost depends on the waiters it wakes and not on
 * how many others the region has, at that offset or elsewhere: it finds the
 * oldest at its offset in at most 64 steps. An asynchronous wait's cancel finds
 * its token in as many.
 *
 * **A blocking wait** (::grcore_wait) needs ::GRCORE_CAPABILITY_BLOCK. The
 * context is parked while it blocks, and any request posted to it ends the
 * wait with ::GRCORE_WAIT_REQUEST. Its place in the queue is kept: the
 * engine polls, and if the poll pauses, a notify that arrives while it is
 * paused is counted and remembered, and ::grcore_wait_continue then returns
 * ::GRCORE_WAIT_OK at once. A run that ends other than paused takes the
 * place back.
 *
 * **An asynchronous wait** (::grcore_wait_async) does not block and needs no
 * capability. A notify resolves it by posting a request kind the engine
 * chose; the engine's handler takes the resolved tokens with
 * ::grcore_wait_async_take, or ::grcore_wait_async_take_from to learn whether
 * the context's own notify resolved them. The engine owns any timeout and ends one with
 * ::grcore_wait_async_cancel.
 *
 * **Record and replay.** A recording context logs what each of these calls
 * answers (b/recorder.h), and a replaying one answers from the log without
 * touching a queue, since the clock, another thread's post and the host's
 * notify are all outside it.
 */

#ifndef GHOTI_IO_GRCORE_B_WAIT_H
#define GHOTI_IO_GRCORE_B_WAIT_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/request.h>
#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief How a wait ended. */
typedef enum GRCORE_WaitOutcome {
  GRCORE_WAIT_OK = 0,        ///< Notified ("ok").
  GRCORE_WAIT_NOT_EQUAL = 1, ///< The word was not the expected value.
  GRCORE_WAIT_TIMED_OUT = 2, ///< The timeout passed first.
  /** A request is pending on the context; the wait is still queued. */
  GRCORE_WAIT_REQUEST = 3
} GRCORE_WaitOutcome;

/** @brief Notify every waiter at an offset. */
#define GRCORE_NOTIFY_ALL SIZE_MAX

/**
 * @brief Blocks until the word at `offset` is notified, if it holds
 *   `expected` now.
 *
 * Reads the word (sequentially consistent) inside the region's critical
 * section; if it is `expected`, queues the context and blocks, parked, until
 * a notify, the timeout, or a request posted to the context.
 *
 * @param context The context. The caller must own it, it must be running, it
 *   must have ::GRCORE_CAPABILITY_BLOCK, and it must not have a wait queued.
 * @param region A region the context has attached.
 * @param offset The byte offset of the word, a multiple of `width`, with the
 *   word inside the region's length.
 * @param width 4 or 8.
 * @param expected The value; for a width of 4, its low 32 bits.
 * @param timeout_ns How long to block, in nanoseconds; ::GRCORE_UNLIMITED
 *   blocks with no limit. Measured as ::grcore_context_wait measures it.
 * @param out_outcome Receives how it ended.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for any of the above, with
 *   nothing queued; ::GRCORE_ERR_CORRUPT when a replay diverges here.
 */
GRCORE_API GRCORE_Result grcore_wait(GRCORE_Context * context,
    GRCORE_Region * region, size_t offset, size_t width, uint64_t expected,
    uint64_t timeout_ns, GRCORE_WaitOutcome * out_outcome);

/**
 * @brief Blocks again on a wait that ended with ::GRCORE_WAIT_REQUEST.
 *
 * @param context The context, as for ::grcore_wait, with a wait queued or
 *   notified since it was interrupted.
 * @param timeout_ns How long to block from now.
 * @param out_outcome Receives how it ended: ::GRCORE_WAIT_OK at once when a
 *   notify arrived meanwhile.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID when no wait was interrupted;
 *   ::GRCORE_ERR_CORRUPT when a replay diverges here.
 */
GRCORE_API GRCORE_Result grcore_wait_continue(GRCORE_Context * context,
    uint64_t timeout_ns, GRCORE_WaitOutcome * out_outcome);

/**
 * @brief Gives up a wait that ended with ::GRCORE_WAIT_REQUEST (the engine
 *   is unwinding). Doing nothing when there is none.
 *
 * @param context The context. The caller must own it.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or another thread.
 */
GRCORE_API GRCORE_Result grcore_wait_abandon(GRCORE_Context * context);

/**
 * @brief Wakes up to `count` waiters at `offset`, oldest first. Any thread;
 *   for a host. A guest's notify goes through ::grcore_wait_notify.
 *
 * @param region The region.
 * @param offset The byte offset.
 * @param count How many; ::GRCORE_NOTIFY_ALL for all.
 * @param out_woken Receives how many were woken; may be NULL.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for a NULL region.
 */
GRCORE_API GRCORE_Result grcore_region_notify(GRCORE_Region * region,
    size_t offset, size_t count, size_t * out_woken);

/**
 * @brief A guest's notify: ::grcore_region_notify on a region the context
 *   has attached, logged while recording and answered from the log in a
 *   replay.
 *
 * @param context The context. The caller must own it, and it must be running.
 * @param region A region the context has attached.
 * @param offset The byte offset, inside the region's length.
 * @param count How many; ::GRCORE_NOTIFY_ALL for all.
 * @param out_woken Receives how many were woken.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID; ::GRCORE_ERR_CORRUPT when a
 *   replay diverges here.
 */
GRCORE_API GRCORE_Result grcore_wait_notify(GRCORE_Context * context,
    GRCORE_Region * region, size_t offset, size_t count, size_t * out_woken);

/**
 * @brief Queues an asynchronous wait if the word at `offset` holds
 *   `expected`.
 *
 * A notify moves it to the context's resolved tokens and posts `kind` to the
 * context. It holds a reference to the region, and its memory is charged to
 * the group, until it is taken or cancelled or the context is destroyed.
 *
 * @param context The context. The caller must own it, and it must be running.
 * @param region A region the context has attached.
 * @param offset As for ::grcore_wait.
 * @param width 4 or 8.
 * @param expected The value.
 * @param kind A request kind defined on the context, other than fuel and
 *   memory, posted when the wait is notified.
 * @param out_outcome Receives ::GRCORE_WAIT_NOT_EQUAL (nothing queued) or
 *   ::GRCORE_WAIT_OK (queued).
 * @param out_token Receives the wait's token when queued, unique for the
 *   context's life.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID (nothing queued);
 *   ::GRCORE_ERR_OOM; ::GRCORE_ERR_CORRUPT when a replay diverges here.
 */
GRCORE_API GRCORE_Result grcore_wait_async(GRCORE_Context * context,
    GRCORE_Region * region, size_t offset, size_t width, uint64_t expected,
    GRCORE_RequestKind kind, GRCORE_WaitOutcome * out_outcome,
    uint64_t * out_token);

/**
 * @brief Takes the oldest notified asynchronous wait, freeing it.
 *
 * @param context The context. The caller must own it, and it must be running.
 * @param out_token Receives its token.
 * @return True when there was one; false when none is resolved (or for a bad
 *   argument, or a replay that diverged here).
 */
GRCORE_API bool grcore_wait_async_take(
    GRCORE_Context * context, uint64_t * out_token);

/**
 * @brief ::grcore_wait_async_take, saying also whether the context woke the
 *   wait itself.
 *
 * An engine that settles its own waiters inside its own notify, and the others
 * from a job, needs to know which a token is. Counting cannot tell it: another
 * thread's notify may take one of the context's waits just before, and then
 * the context's own takes one fewer. So the notify records it on the wait as
 * it takes it off the queue.
 *
 * Tokens come in the order they were notified in, as from
 * ::grcore_wait_async_take; the two may be mixed.
 *
 * @param context The context. The caller must own it, and it must be running.
 * @param out_token Receives its token.
 * @param out_own Receives true exactly when a ::grcore_wait_notify made by
 *   this same context took the wait; false for another context's, and for a
 *   host's ::grcore_region_notify.
 * @return True when there was one. False, with nothing written, when none is
 *   resolved, for a bad argument, or for a replay that diverged here.
 */
GRCORE_API bool grcore_wait_async_take_from(
    GRCORE_Context * context, uint64_t * out_token, bool * out_own);

/**
 * @brief Ends an asynchronous wait that timed out.
 *
 * @param context The context. The caller must own it, and it must be running.
 * @param token The wait's token.
 * @param out_notified Receives false when the wait was still queued (it is
 *   now gone: it timed out), or true when a notify came first (it stays, to
 *   be taken).
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for an unknown token;
 *   ::GRCORE_ERR_CORRUPT when a replay diverges here.
 */
GRCORE_API GRCORE_Result grcore_wait_async_cancel(
    GRCORE_Context * context, uint64_t token, bool * out_notified);

/**
 * @brief How many waiters, blocking and asynchronous, are queued at an
 *   offset now. Any thread; a snapshot for tests and tools.
 *
 * @param region The region.
 * @param offset The byte offset.
 * @return The count; 0 for NULL.
 */
GRCORE_API size_t grcore_region_waiters(GRCORE_Region * region, size_t offset);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_WAIT_H
