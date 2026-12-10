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
 * @file poll.h
 * @stability stable
 *
 * The poll and its four fixed phases (AD-5).
 *
 * An engine polls at function entry, at loop back-edges and at throw points
 * (AD-4); a native whose work the guest controls polls through
 * ::grcore_runtime_poll. The fast path, with no request pending, is one
 * atomic load and one branch and runs nothing. Otherwise the slow path runs
 * the phases in order, which `core` owns and a service can only register into:
 *
 *  1. DECIDE: handlers vote a verdict. They are side-effect-free, the votes
 *     are levels (re-decided at every poll), and the strongest vote wins:
 *     continue, then pause, then unwind. Votes are kept per registration, so
 *     the winning set of keys and the unwind result do not depend on the order
 *     the handlers ran in. The built-in keys decide first, then the keyed
 *     ones.
 *  2. ACT: handlers carry the verdict out, in registration order. A collector
 *     runs here, so it runs before a memory verdict is reached.
 *  3. OBSERVE: read-only handlers.
 *  4. YIELD: only when the verdict is continue, in registration order. A
 *     handler here may still vote, and so raise the verdict.
 *
 * DECIDE and OBSERVE handlers must commute. The phase-shuffle mode, which
 * runs them in a seeded random order, is how a test checks that they do
 * (::grcore_context_set_phase_shuffle). They are given no API that allocates
 * or reaches a collection point.
 *
 * The poll must be called by the context's owner while it is running.
 */

#ifndef GHOTI_IO_GRCORE_B_POLL_H
#define GHOTI_IO_GRCORE_B_POLL_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/key.h>
#include <ghoti.io/runtime-core/b/request.h>
#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What a poll decided, weakest to strongest. */
typedef enum {
  GRCORE_VERDICT_CONTINUE = 0, ///< Carry on.
  GRCORE_VERDICT_PAUSE,        ///< Return from `run` to the host.
  GRCORE_VERDICT_UNWIND        ///< Stop the guest; `run` returns an error.
} GRCORE_Verdict;

/** @brief Where a poll was: a source file and line, or any name an engine
 *   chooses. The strings must outlive the context's use of the location. */
typedef struct GRCORE_Location {
  const char * file; ///< A string with static storage, usually `__FILE__`.
  int line;          ///< A line number.
} GRCORE_Location;

/** @brief The location of the expression that names it. */
#ifdef __cplusplus
#define GRCORE_HERE (GRCORE_Location{__FILE__, __LINE__})
#else
#define GRCORE_HERE ((GRCORE_Location){__FILE__, __LINE__})
#endif

/** @brief A poll at the place it is written. */
#define GRCORE_POLL(context) grcore_poll((context), GRCORE_HERE)

/**
 * @brief Polls.
 *
 * With no request pending this returns ::GRCORE_VERDICT_CONTINUE after one
 * load: the context must not be NULL, and nothing else is checked, so a poll
 * made outside `run` with nothing pending is a harmless continue. Otherwise it
 * runs the phases. On a pause the context stays at-poll and the caller must
 * unwind its C frames and return ::GRCORE_STEP_PAUSED from the entry
 * function; `run` completes the transition. On an unwind the caller does the
 * same with ::GRCORE_STEP_UNWOUND.
 *
 * On the slow path, a poll made by a thread that does not own the context, or
 * while the context is not running, returns ::GRCORE_VERDICT_UNWIND and
 * changes no lifecycle state. The owner can then read ::GRCORE_ERR_INVALID
 * from ::grcore_context_unwind_result; a non-owner writes nothing.
 *
 * @param context The context.
 * @param location Where this poll is, kept as the pause location.
 * @return The verdict.
 */
GRCORE_API GRCORE_Verdict grcore_poll(
    GRCORE_Context * context, GRCORE_Location location);

/**
 * @brief The poll for natives (AD-21): charges `work`, then polls; it
 *   continues or unwinds, and defers a pause.
 *
 * A native whose work the guest controls calls this at a bounded interval of
 * work. A pause verdict is **deferred** to the next poll of a guest frame
 * (RC-4): this returns ::GRCORE_OK, every handler of this poll is told
 * continue (so one that acts on a pause acts once, when the pause is taken),
 * the YIELD phase does not run, and every request whose key voted for the
 * pause is posted again, so the next guest poll asks the same handlers and
 * pauses. ::grcore_context_pause_deferred is then true: a resumable native
 * that is a long loop reads it at a work-unit boundary and returns its
 * engine's `PENDING`, so the run pauses within its stated work bound. Unwind
 * verdicts act at once: terminate and a budget unwind return the unwind
 * result here. A pause deferred from inside a nested activation that cannot
 * pause becomes an unwind at the guest poll that takes it (AD-5).
 *
 * @param context The context.
 * @param work The fuel to charge for the work done since the last call.
 * @param location Where this poll is.
 * @return ::GRCORE_OK to continue; otherwise the unwind result, which the
 *   native returns to its caller (::GRCORE_ERR_LIMIT for a budget).
 */
GRCORE_API GRCORE_Result grcore_runtime_poll(
    GRCORE_Context * context, uint64_t work, GRCORE_Location location);

/**
 * @brief The poll for an engine operation that cannot pause: charges `work`,
 *   then polls; it continues or unwinds, and a pause is an unwind.
 *
 * Some work the guest sizes runs inside one step that the engine cannot
 * leave and come back to: a copy, a repetition or a comparison inside one
 * instruction, a host callback's own polling. Deferring a pause there (as
 * ::grcore_runtime_poll does) would let that work run to its end, which the
 * program controls, before the pause is taken. So this poll treats the
 * operation as a nested activation that cannot pause is treated (AD-5): a
 * pause verdict becomes an unwind with ::GRCORE_ERR_LIMIT, and the keys that
 * asked for the pause stay readable as the reason
 * (::grcore_context_unwind_reason reads ::GRCORE_UNWIND_VERDICT). A pause an
 * earlier ::grcore_runtime_poll deferred is asked again here, and unwinds
 * too. Terminate and the budget unwinds act as they do for every poll.
 *
 * An operation that can stop at a work-unit boundary and be resumed calls
 * ::grcore_runtime_poll instead, and returns its engine's `PENDING` when
 * ::grcore_context_pause_deferred says a pause is owed.
 *
 * @param context The context.
 * @param work The fuel to charge for the work done since the last call.
 * @param location Where in the operation; passed to the handlers.
 * @return ::GRCORE_OK to continue, or the unwind's result; ::GRCORE_ERR_INVALID
 *   for NULL or a thread that does not own the context.
 */
GRCORE_API GRCORE_Result grcore_runtime_poll_opaque(
    GRCORE_Context * context, uint64_t work, GRCORE_Location location);

/**
 * @brief The poll an engine takes after an allocation of its own was refused
 *   (RC-5, AD-21).
 *
 * An allocation past the budget is served from the reserve; one the reserve
 * cannot serve returns NULL from the context's allocator and counts a refusal
 * (::grcore_context_memory_refusals). The engine then puts its frame back at
 * the start of the operation's current dispatch step, with nothing of the step
 * done (the frame's poll identity is the operation's), and takes this poll.
 * It always takes the slow path. ACT handlers are asked to reclaim
 * (::grcore_pollcall_reclaim_requested) and the memory key votes pause, so the
 * host sees the memory key as the reason, may raise the budget
 * (::grcore_context_set_memory_bytes) and resume; the engine retries the step.
 * Every other key votes as at any poll, and an unwind wins as usual. Inside a
 * nested activation that cannot pause, the pause is an unwind with
 * ::GRCORE_ERR_LIMIT (AD-5). It never returns ::GRCORE_VERDICT_CONTINUE.
 *
 * It is a guest poll. A refusal inside an opaque host function, or inside a
 * host callback's own C frame, is not answered with this poll: the function
 * sees NULL and fails, and the engine ends the run with
 * ::grcore_context_unwind_out_of_memory.
 *
 * @param context The context. The caller must own it and be inside `run`.
 * @param location Where the poll is.
 * @return ::GRCORE_VERDICT_PAUSE (return the entry's `PAUSED`; the resume
 *   retries the step) or ::GRCORE_VERDICT_UNWIND (the result is
 *   ::grcore_context_unwind_result; ::GRCORE_ERR_INVALID for NULL, a
 *   non-owner, or outside a run, when nothing changes).
 */
GRCORE_API GRCORE_Verdict grcore_allocation_poll(
    GRCORE_Context * context, GRCORE_Location location);

/**
 * @brief Whether a runtime poll deferred a pause that no guest poll has taken
 *   yet (RC-4).
 *
 * True from the deferring ::grcore_runtime_poll until the next poll of a
 * guest frame that reaches the slow path, and false at the start of a run or
 * a resume.
 *
 * @param context The context.
 * @return True if a pause is owed; false otherwise, and for NULL.
 */
GRCORE_API bool grcore_context_pause_deferred(const GRCORE_Context * context);

/**
 * @brief Enters a nested activation (AD-5).
 *
 * A nested activation is a YIELD run, an evaluation while paused, or a
 * re-entry from an opaque host function. It cannot pause to the host, so
 * while any is open a pause verdict at a guest poll becomes an unwind with
 * ::GRCORE_ERR_LIMIT (a runtime poll defers it, and the guest poll that takes
 * it unwinds); the keys that asked
 * for the pause stay readable as the reason. Terminate is unaffected: it stays
 * pending until the outermost `run` returns, so the nested poll unwinds, and
 * so does the outer one after the nested unwind and its leave.
 *
 * Engines do not call this directly: A's activation records do, for an
 * activation recorded as nested.
 *
 * @param context The context. The caller must own it.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or a non-owner.
 */
GRCORE_API GRCORE_Result grcore_context_nested_enter(GRCORE_Context * context);

/**
 * @brief Leaves a nested activation.
 *
 * @param context The context. The caller must own it.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a non-owner or a
 *   depth of zero.
 */
GRCORE_API GRCORE_Result grcore_context_nested_leave(GRCORE_Context * context);

/**
 * @brief How many nested activations are open.
 *
 * @param context The context.
 * @return The depth; zero for NULL.
 */
GRCORE_API uint64_t grcore_context_nested_depth(const GRCORE_Context * context);

/**
 * @brief The phase being run.
 *
 * @param call The poll in progress.
 * @return The phase; ::GRCORE_PHASE_NONE for NULL.
 */
GRCORE_API GRCORE_Phase grcore_pollcall_phase(const GRCORE_PollCall * call);

/**
 * @brief Whether a request is pending, as this poll sees it.
 *
 * The answer is what was pending when the poll started, the same for every
 * handler of the poll. A handler that clears its own request, as a service
 * does once it has acted on it, does not change what the handlers after it are
 * told; neither does a post that arrives while the poll runs, which the next
 * poll sees. This is what lets DECIDE and OBSERVE handlers commute.
 * ::grcore_context_request_pending reads the request as it is now, and a
 * handler must not use it for a decision.
 *
 * @param call The poll in progress.
 * @param kind The kind.
 * @return True if pending.
 */
GRCORE_API bool grcore_pollcall_pending(
    const GRCORE_PollCall * call, GRCORE_RequestKind kind);

/**
 * @brief The verdict so far: continue during DECIDE, the DECIDE result during
 *   ACT and OBSERVE, and continue during YIELD.
 *
 * @param call The poll in progress.
 * @return The verdict.
 */
GRCORE_API GRCORE_Verdict grcore_pollcall_verdict(const GRCORE_PollCall * call);

/**
 * @brief Whether this poll may pause to the host.
 *
 * True exactly for a ::grcore_poll made outside every nested activation, or
 * inside only nested activations that are resumable boundaries (one the run can
 * be resumed through): a pause verdict voted there ends the run as a pause.
 * False for the runtime poll (::grcore_runtime_poll), where a pause verdict is
 * deferred to the next guest poll, inside a nested activation, where it
 * becomes an unwind with ::GRCORE_ERR_LIMIT, and for NULL. A
 * handler that would vote to pause only for the host's benefit, such as a
 * debugger, asks first, because a pause refused here would change the
 * program: it would end the run it only meant to look at.
 *
 * @param call The poll in progress.
 * @return True if a pause verdict would return from `run` to the host.
 */
GRCORE_API bool grcore_pollcall_pause_allowed(const GRCORE_PollCall * call);

/**
 * @brief Whether the context is over its memory budget and has not yet been
 *   given the chance to reclaim, so an ACT handler that can collect should.
 *
 * @param call The poll in progress.
 * @return True during the ACT phase of the first poll over budget.
 */
GRCORE_API bool grcore_pollcall_reclaim_requested(const GRCORE_PollCall * call);

/**
 * @brief Votes a verdict. Valid in DECIDE and YIELD only.
 *
 * A handler's vote is its strongest one. The vote counts for the registration
 * being run, whatever order handlers run in.
 *
 * @param call The poll in progress.
 * @param verdict The vote.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID in another phase or for a
 *   value outside the enum.
 */
GRCORE_API GRCORE_Result grcore_pollcall_vote(
    GRCORE_PollCall * call, GRCORE_Verdict verdict);

/**
 * @brief Sets what `run` returns if this handler's unwind vote wins.
 *
 * Valid in DECIDE and YIELD. The default is ::GRCORE_ERR_LIMIT. When several
 * handlers vote to unwind, the lowest registration index wins, built-in keys
 * first.
 *
 * @param call The poll in progress.
 * @param result ::GRCORE_ERR_LIMIT or ::GRCORE_ERR_GUEST.
 * @return ::GRCORE_OK or ::GRCORE_ERR_INVALID.
 */
GRCORE_API GRCORE_Result grcore_pollcall_set_unwind_result(
    GRCORE_PollCall * call, GRCORE_Result result);

/**
 * @brief The built-in key for a core request kind.
 *
 * These are the keys that appear in a pause's key list for terminate, time,
 * interrupt, fuel and memory.
 *
 * @param kind One of ::GRCORE_REQUEST_TERMINATE to ::GRCORE_REQUEST_MEMORY.
 * @return A static key; NULL for any other kind.
 */
GRCORE_API const GRCORE_Key * grcore_core_key(GRCORE_RequestKind kind);

/**
 * @brief Turns the phase-shuffle test mode on or off.
 *
 * With it on, the DECIDE handlers (after the built-ins) and the OBSERVE
 * handlers run in an order drawn from `seed`, which differs from poll to poll.
 * Handlers that commute give the same verdict and key list for every seed.
 *
 * @param context The context. The caller must own it.
 * @param enabled Whether to shuffle.
 * @param seed The seed.
 * @return ::GRCORE_OK or ::GRCORE_ERR_INVALID.
 */
GRCORE_API GRCORE_Result grcore_context_set_phase_shuffle(
    GRCORE_Context * context, bool enabled, uint64_t seed);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_POLL_H */
