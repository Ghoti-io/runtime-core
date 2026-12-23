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
 * Context, private part: the layout, the lifecycle configurations and the one
 * checked transition that `run` and the poll will use (AD-20).
 */

#ifndef GHOTI_IO_GRCORE_B_CONTEXT_INTERNAL_H
#define GHOTI_IO_GRCORE_B_CONTEXT_INTERNAL_H

#include <ghoti.io/runtime-core/macros.h>

#include "account_internal.h"
#include "handles_internal.h"
#include "wait_internal.h"

#include <ghoti.io/runtime-core/b/budget.h>
#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/options.h>
#include <ghoti.io/runtime-core/b/poll.h>
#include <ghoti.io/runtime-core/b/recorder.h>
#include <ghoti.io/runtime-core/b/request.h>
#include <ghoti.io/runtime-core/b/roots.h>
#include <ghoti.io/runtime-core/b/run.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief A lifecycle configuration: the public state, with "parked" split
 *   into its two kinds, because only one of them can migrate.
 */
typedef enum {
  GRCORE_CONFIG_PARKED_OUTSIDE = 0, ///< Not inside `run`.
  GRCORE_CONFIG_PARKED_INSIDE,      ///< Inside `run`, in a host call.
  GRCORE_CONFIG_RUNNING,            ///< Executing guest code.
  GRCORE_CONFIG_AT_POLL,            ///< At a poll, a handler working.
  GRCORE_CONFIG_PAUSED,             ///< `run` returned with a pause.
  GRCORE_CONFIG_COUNT
} GRCORE_ContextConfig;

/** @brief One registration. */
typedef struct GRCORE_Registration {
  const GRCORE_Key * key;
  void * value;
} GRCORE_Registration;

/** @brief One handler's vote in a poll, kept by registration index. */
typedef struct GRCORE_Vote {
  GRCORE_Verdict verdict;  ///< The handler's strongest vote.
  GRCORE_Result result;    ///< What `run` returns if it votes to unwind.
} GRCORE_Vote;

/** @brief One fuel scope (AD-21): an exclusive budget under the ceiling. */
typedef struct GRCORE_FuelScope {
  uint64_t id;     ///< From a per-context serial; never reused.
  uint64_t budget; ///< What the scope may use itself; may be UNLIMITED.
  uint64_t used;   ///< Charged while this scope was the innermost.
  GRCORE_ScopePolicy policy;
} GRCORE_FuelScope;

/** @brief One root source with the value it was added with. */
typedef struct GRCORE_RootEntry {
  const GRCORE_RootSource * source;
  void * value;
} GRCORE_RootEntry;

/** A registry a context has attached (RC-8, typereg.c). */
typedef struct GRCORE_ContextRegistry {
  struct GRCORE_TypeRegistry * registry; ///< One reference, the attachment's.
  bool pinned; ///< An instance of a type of it entered the heap.
} GRCORE_ContextRegistry;

struct GRCORE_Context {
  GRCORE_Group * group;
  GRCORE_Options * options; ///< The context's own copy.
  GRCORE_Meter meter;
  GRCORE_Counting counting;
  uintptr_t owner; ///< 0, or a thread id. `__atomic` builtins only.
  GRCORE_ContextConfig config; ///< Guarded by the ownership protocol.
  GRCORE_Registration * registrations;
  size_t registration_count;
  size_t registration_capacity;
  bool tearing_down; ///< Set by destroy; the owner's thread only.

  /* Requests (AD-4). The word and the kind count are the only fields another
   * thread reads, and only a port does, under its mutex. */
  /* 8-aligned for the `__atomic` builtins, and so for compiled code: an int64_t is only
   * 4-aligned on 32-bit x86. */
  GRCORE_ALIGN8 uint64_t request_word; ///< Bit k is kind k below 63; bit 63: overflow.

  /* Compiled code (AD-28). Both are read and written by compiled code at the
   * offsets a/layout.h states, so they sit in the context, which compiled code
   * already holds, and never move. Owner thread only. `walk_cell` is where
   * compiled code records its frame base and the return address of the call it
   * is about to make, before any call that can reach a GC point; it is moved
   * into the innermost activation record at the next activation entry and at a
   * walk (a/compiled.h). `native_limit` is the lowest address compiled code may
   * grow the native stack to, set at every run, resume and re-entry from the
   * native-stack byte budget; zero means no limit. */
  uintptr_t walk_cell[2];
  uintptr_t native_limit;
  uint32_t kind_count;   ///< Service kinds defined. `__atomic` builtins.
  const GRCORE_Key ** kind_keys; ///< Owner only; `kind_count` entries.
  size_t kind_capacity;
  GRCORE_Port * port;    ///< The context's own reference. Owner only.
  /* Following (b/request.h): the context whose stop requests this one also
   * receives, and the contexts that receive this one's. Under the group's
   * `follow_mutex`. */
  GRCORE_Context * leader;
  GRCORE_Context ** followers;
  size_t follower_count;
  size_t follower_capacity;
  /* What the poll in progress sees as pending (AD-5): the request word and
   * the overflow set, copied when the poll starts. A handler that clears its
   * own request does not change what a handler after it is told. The overflow
   * array is sized when a kind is defined, so a poll never allocates. */
  uint64_t poll_word;
  uint64_t * poll_overflow; ///< Bit i is kind 63 + i.
  size_t poll_overflow_words;

  /* Budgets (AD-21). Owner only. */
  uint64_t fuel_used;
  uint64_t fuel_limit;
  uint64_t depth[2];
  /* The options' guest and native depth limits, indexed like `depth`. Copied
   * when the context is made: the options are the context's own copy and
   * nothing changes them after, and every JIT, NATIVE and REENTRY activation
   * record reads the native one, which through the opaque options was a call. */
  uint64_t depth_limit[2];
  bool reclaim_tried;    ///< The collector has had its chance at this overage.

  /* Fuel scopes (AD-21), outermost first. Owner only; allocated through the
   * counting allocator and freed at destroy. */
  GRCORE_FuelScope * fuel_scopes;
  size_t fuel_scope_count;
  size_t fuel_scope_capacity;
  uint64_t fuel_scope_serial;
  /* Set by the last slow poll: the id of the scope whose exhaustion alone
   * made it unwind, or zero. Closing that scope clears the unwind. */
  uint64_t scoped_unwind;
  bool fuel_vote_scoped; ///< DECIDE's fuel vote was a scoped unwind.

  /* Nested activations (AD-5): a pause inside one becomes a limit unwind. */
  uint64_t nested;
  uint64_t resumable_boundaries;

  /* Root sources (AD-18). Owner only. */
  GRCORE_RootEntry * roots;
  size_t root_count;
  size_t root_capacity;

  /* The cross-heap handle table (b/handles.h): this context's part in it, made
   * on first use and freed by destroy. Touched only by the owning thread, and
   * under the table's lock. */
  GRCORE_HandleParty * handle_party;

  /* The poll. One block, sized for the registrations the table can hold, so a
   * poll never allocates: `votes` and `verdict_keys` have the built-in kinds
   * first, then one entry per registration, and `order` one per registration. */
  GRCORE_Vote * votes;
  const GRCORE_Key ** verdict_keys;
  size_t * order;
  size_t scratch_capacity;       ///< Registrations the block was sized for.
  size_t verdict_key_count;
  GRCORE_Location pause_location;
  GRCORE_Verdict last_verdict;   ///< What the last slow poll decided.
  GRCORE_Result unwind_result;
  bool shuffle;                  ///< The phase-shuffle test mode.
  uint64_t shuffle_state;

  /* run */
  GRCORE_EntryFn entry;
  void * entry_state;
  uint64_t run_epoch; ///< Increments on every accepted run or resume.
  /** Called as `run` or `resume` returns, with the context: the guest stack's
   *  (A's) one place to act once no compiled frame can be on the native stack. */
  void (*run_return)(GRCORE_Context *);
  /** This context's draw of the group's sequence (b/seeds.h). Last: compiled
   *  code reaches members of this struct at offsets the layout descriptor
   *  reports, and a member added in front would move every one of them. */
  uint64_t seed;
  /** The codec in force during a root enumeration (b/roots.h); after `seed`
   *  for the same reason `seed` is where it is. */
  const GRCORE_ValueCodec * root_codec;
  /** The collector cell (a/collector.h): the attached heap's state block,
   *  which compiled code reaches at the offset the layout descriptor reports.
   *  Stored and handed back, never read through. After `root_codec` for the
   *  reason `seed` is where it is. */
  void * collector_cell;
  /** The attached heap's descriptors, read in place; NULL when none is
   *  attached. */
  const struct GRCORE_BarrierDescriptor * collector_barrier;
  const struct GRCORE_AllocDescriptor * collector_alloc;
  /** Called by every runtime poll, before it polls: the guest stack's (A's)
   *  count of the polls a host callback makes (RC-2). NULL until an engine
   *  registers. Last, for the reason `seed` is where it is. */
  void (*runtime_poll_note)(GRCORE_Context *);
  /** A runtime poll deferred a pause, which the next slow guest poll takes
   *  (RC-4). Cleared there, and at the start of a run or a resume. */
  bool pause_deferred;
  /** The slow poll in progress is an allocation poll (RC-5): the memory key
   *  votes pause and the collector is asked to reclaim. Set and cleared by
   *  grcore_allocation_poll around its one poll. */
  bool allocation_poll;
  /** Why the run unwound (RC-27); NONE from the start of each run or resume. */
  GRCORE_UnwindReason unwind_reason;
  /** The index-masking policy (RC-20), from the options; fixed for life. */
  bool index_masking;
  /** The persistent-handle table (RC-6, persistent.c). Entries are never
   *  moved but by growth; `persistent_free` heads a list of FREE slots
   *  threaded through their `word`, or is UINT32_MAX. */
  struct GRCORE_PersistentEntry * persistent;
  uint32_t persistent_capacity;
  uint32_t persistent_used;       ///< Slots ever handed out (the high-water index).
  uint32_t persistent_live;       ///< LIVE entries: what the limit counts.
  uint32_t persistent_revoked;    ///< REVOKED tombstones not yet released.
  uint32_t persistent_free;
  uint32_t persistent_limit;
  bool deterministic; ///< From the options; fixed for the context's life (RC-15).
  /** What the host granted (RC-13); fixed for the context's life. */
  GRCORE_Capabilities capabilities;
  /** The context's one blocking wait (RC-12, wait.c), its node embedded so
   *  that waiting never allocates; whether it ended with a request and is
   *  still the context's to continue; its asynchronous waits, by token
   *  (owner thread); and the last token handed out. */
  GRCORE_WaitNode wait_node;
  bool wait_interrupted;
  GRCORE_WaitIndex wait_async;
  uint64_t wait_tokens;
  /** The shared regions this context has attached (RC-10, region.c); each
   *  holds one reference. Owner thread only. */
  struct GRCORE_Region ** regions;
  size_t nregions;
  size_t regions_cap;
  /** Bytes charged with grcore_context_charge_external and not released or
   *  detached (RC-22, charge.c); on the meter too. Owner thread only. */
  uint64_t external_bytes;
  /** The type registries attached, in attach order (RC-8, typereg.c);
   *  released last at destroy. Owner thread only. */
  GRCORE_ContextRegistry * typereg;
  size_t ntypereg;
  size_t typereg_cap;
  uint64_t persistent_generation; ///< The last generation issued.
  uint32_t * persistent_young;    ///< Indices created or set since the last age.
  uint32_t persistent_young_count;
  uint32_t persistent_young_capacity;
  /** Record and replay (RC-16, recorder.c). The mode is read by other
   *  threads' posts, with `__atomic` builtins; everything else is the owner's.
   *  A replay's log is the caller's: `replay_at` is the offset of the next
   *  record, `replay_left` how many remain. When the next record is a
   *  request, `replay_armed` is set and the fuel charge that reaches
   *  `replay_wake_at` raises the overflow signal so the poll there is slow. */
  int recorder_mode;
  /** The last snapshot take or restore's failure (b/snapshot.h). */
  GRCORE_SnapshotFailure snapshot_failure;
  struct GRCORE_Recorder * recorder;
  const unsigned char * replay_log;
  size_t replay_size;
  size_t replay_at;
  uint64_t replay_left;
  uint64_t replay_wake_at;
  bool replay_armed;
  const char * replay_divergence;
};

/** Whether the context is replaying a log; any thread (recorder.c). */
bool grcore_context_replaying(const GRCORE_Context * context);

/** Ends a replay with a divergence (recorder.c): the next poll unwinds. */
void grcore_replay_diverge(GRCORE_Context * context, const char * what);

/** At a slow poll of a replaying context, before anything changes: settles
 *  the wake, delivers the logged requests at their position, or decides the
 *  poll itself. Returns true when the poll is decided, with the verdict in
 *  `*out_verdict` and its result in `*out_result` (recorder.c). */
bool grcore_replay_poll(GRCORE_Context * context,
    GRCORE_Verdict * out_verdict, GRCORE_Result * out_result);

/** At a slow poll of a recording context, after the requests' snapshot:
 *  logs the postable ones (recorder.c). */
void grcore_record_poll(GRCORE_Context * context);

/** Ends recording or replaying at the context's destruction (recorder.c). */
void grcore_context_recorder_teardown(GRCORE_Context * context);

/** Clears the overflow signal unless an overflow kind is really pending; the
 *  replay's wake raises it with nothing behind it (request.c). */
void grcore_context_settle_overflow_signal(GRCORE_Context * context);

/** The pending overflow words, trailing zero words dropped: their count, and
 *  up to `capacity` of them in `out` (request.c). */
size_t grcore_context_overflow_live(
    const GRCORE_Context * context, uint64_t * out, size_t capacity);

/** Makes the overflow kinds set in `words` pending (request.c). */
GRCORE_Result grcore_context_overflow_raise(
    GRCORE_Context * context, const uint64_t * words, size_t count);

/** Frees the persistent-handle table (persistent.c); at context destroy. */
void grcore_persistent_free(GRCORE_Context * context);

/** Visits every live persistent entry as a precise root (persistent.c);
 *  called by grcore_context_enumerate_roots after the root sources. */
void grcore_persistent_enumerate(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor);

/**
 * @brief An identifier of the calling thread, never zero and never reused.
 *
 * Assigned lazily from a global atomic counter on a thread's first call, so a
 * thread that has ended can never share its id with a later one.
 */
uintptr_t grcore_thread_id(void);

/*
 * The calling thread's id, or zero for a thread that has not been given one
 * yet. The owner check reads it on every guarded call, several times in each
 * call of compiled code. It keeps the default TLS model, which a library
 * loaded by `dlopen` must have; on x86-64 and i386 the library is compiled
 * with TLS descriptors (`-mtls-dialect=gnu2`, the Makefile), which aarch64
 * GCC uses by default, so a read in a library the loader placed in static TLS
 * costs a call of a two-instruction resolver instead of `__tls_get_addr`.
 * `make check-tls` holds the built library to that. design.md, "A cheaper
 * activation record", has the measurement and the alternatives.
 */
#ifdef __cplusplus
/* The unit tests include this header from C++, where the keyword differs. */
extern thread_local uintptr_t grcore_thread_self;
#else
extern _Thread_local uintptr_t grcore_thread_self;
#endif

/**
 * @brief Whether the calling thread owns the context (acquire load), without
 *   a call.
 *
 * A thread with no id yet owns nothing: every owner a context has held was a
 * thread's id, given out once and never zero, and a released context's owner
 * is zero, which must not match a thread that has never asked for an id. So
 * the comparison is against the id as it is, and no id is assigned here.
 */
static inline bool grcore_context_owned_inline(const GRCORE_Context * context) {
  uintptr_t self = grcore_thread_self;
  return self != 0 &&
      __atomic_load_n(&context->owner, __ATOMIC_ACQUIRE) == self;
}

/** @brief Whether the calling thread owns the context (acquire load). */
/** Releases every registry attachment and pin of a context being destroyed,
 *  after everything else that could read a type (typereg.c). */
void grcore_context_registries_free(GRCORE_Context * context);

/** Releases every region the context has attached, and its list (region.c). */
void grcore_context_regions_free(GRCORE_Context * context);

bool grcore_context_owned_by_caller(const GRCORE_Context * context);

/**
 * @brief One step into a depth budget, for a context and kind the caller has
 *   already validated: ::GRCORE_ERR_LIMIT at the limit, else one is counted.
 *
 * ::grcore_context_enter_depth is this behind its argument checks, and an
 * activation record's entry calls it directly, so the two cannot disagree on
 * the limit.
 */
static inline GRCORE_Result grcore_context_depth_step_in(
    GRCORE_Context * context, GRCORE_DepthKind kind) {
  if (context->depth[kind] >= context->depth_limit[kind]) {
    return GRCORE_ERR_LIMIT;
  }
  context->depth[kind]++;
  return GRCORE_OK;
}

/**
 * @brief One step out of a depth budget, for a validated context and kind:
 *   false, with nothing changed, when the count is already zero.
 */
static inline bool grcore_context_depth_step_out(
    GRCORE_Context * context, GRCORE_DepthKind kind) {
  if (context->depth[kind] == 0) {
    return false;
  }
  context->depth[kind]--;
  return true;
}

/**
 * @brief Recomputes the derived fuel and memory requests from the budgets, so
 *   each bit is set exactly when its condition holds.
 */
void grcore_context_refresh_derived(GRCORE_Context * context);

/** @brief Whether the fuel ceiling (the request budget) is exhausted. */
static inline bool grcore_fuel_ceiling_exhausted(const GRCORE_Context * c) {
  return c->fuel_used > c->fuel_limit;
}

/** @brief The innermost fuel scope; NULL if none is open. */
static inline const GRCORE_FuelScope * grcore_fuel_scope_innermost(
    const GRCORE_Context * c) {
  return c->fuel_scope_count == 0 ? NULL
                                  : &c->fuel_scopes[c->fuel_scope_count - 1];
}

/** @brief Whether the innermost fuel scope has used more than its budget. */
static inline bool grcore_fuel_scope_exhausted(const GRCORE_Context * c) {
  const GRCORE_FuelScope * s = grcore_fuel_scope_innermost(c);
  return s != NULL && s->used > s->budget;
}

/** @brief Copies the pending requests for the poll that is starting. */
void grcore_context_snapshot_requests(GRCORE_Context * context);

/** @brief Whether `kind` was pending when the poll in progress started. */
bool grcore_context_snapshot_pending(
    const GRCORE_Context * context, GRCORE_RequestKind kind);

/** @brief Clears the terminate request. Only the end of `run` does this. */
/** Sets the function called as `run` or `resume` returns. Owner only. */
void grcore_context_set_run_return(GRCORE_Context * context, void (*fn)(GRCORE_Context *));

/** Sets the hook every runtime poll calls first (RC-2). */
void grcore_context_set_runtime_poll_note(
    GRCORE_Context * context, void (*fn)(GRCORE_Context *));

void grcore_context_clear_terminate(GRCORE_Context * context);

/** Posts again every request in this poll's snapshot whose kind's key is
 *  among the verdict keys, so a pause a runtime poll deferred is asked for
 *  again at the next poll (RC-4). The owner, inside the poll. */
void grcore_context_repost_verdict_requests(GRCORE_Context * context);

/** @brief Clears time and interrupt, which `resume` acknowledges. */
/** The core key that votes for a built-in request kind, or NULL for a kind that is not one. */
const GRCORE_Key * grcore_core_key(GRCORE_RequestKind kind);

/** Clears the named edge requests, the ones a pause told the host about. A time
 *  or interrupt posted after that pause was never seen and stays pending. */
void grcore_context_clear_edge_requests(
    GRCORE_Context * context, bool time, bool interrupt);

/**
 * @brief The context's port, created if it has none. No reference is taken.
 *
 * @return ::GRCORE_OK or ::GRCORE_ERR_OOM.
 */
GRCORE_Result grcore_context_port_ensure(
    GRCORE_Context * context, GRCORE_Port ** out_port);

/** @brief Cuts the port from the context and drops the context's reference. */
void grcore_context_port_detach(GRCORE_Context * context);

/** @brief Sets `bits` (stop requests only) on every follower of `context`.
 *  Takes the group's follow lock: a caller may hold a port's mutex. */
void grcore_context_mirror_to_followers(GRCORE_Context * context, uint64_t bits);

/** @brief At the start of a run or a resume: a follower takes the stop
 *  requests its leader has pending, which its own copy, cleared by the end
 *  of its last run, may have lost. */
void grcore_context_follow_sync(GRCORE_Context * context);

/** @brief At destroy: the context leaves its leader and frees its followers. */
void grcore_context_follow_detach(GRCORE_Context * context);

/**
 * @brief Blocks until the context's request word is non-zero or the timeout
 *   passes.
 *
 * @return True if the word is non-zero.
 */
bool grcore_port_wait(
    GRCORE_Port * port, const GRCORE_Context * context, uint64_t timeout_ns);

/**
 * @brief Moves a context along one of the eight legal lifecycle edges.
 *
 * The legal edges are PARKED_OUTSIDE to RUNNING (run begins), RUNNING to
 * AT_POLL, AT_POLL to RUNNING, AT_POLL to PAUSED, PAUSED to RUNNING (resume),
 * RUNNING to PARKED_INSIDE (park), PARKED_INSIDE to RUNNING (unpark) and
 * RUNNING to PARKED_OUTSIDE (run ends).
 *
 * @param context The context. The caller must own it.
 * @param to The configuration to enter.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID with the state unchanged for an
 *   illegal edge, a non-owner, or a NULL or out-of-range argument.
 */
GRCORE_Result grcore_context_transition(
    GRCORE_Context * context, GRCORE_ContextConfig to);

/* ---- Reading a key ------------------------------------------------------
 *
 * A key states how large it is (key.h). A member after `destroy` is read only
 * through these, which treat a member the key's `size` does not cover as NULL;
 * registration has already refused a key too small to hold the members before
 * it, so `name`, `cardinality`, `phase` and `destroy` are read directly. */

static inline GRCORE_PollHandler grcore_key_poll(const GRCORE_Key * key) {
  return GRCORE_KEY_HAS(key, poll) ? key->poll : NULL;
}
static inline GRCORE_SnapshotHook grcore_key_snapshot(const GRCORE_Key * key) {
  return GRCORE_KEY_HAS(key, snapshot) ? key->snapshot : NULL;
}
static inline GRCORE_RestoreHook grcore_key_restore(const GRCORE_Key * key) {
  return GRCORE_KEY_HAS(key, restore) ? key->restore : NULL;
}
static inline GRCORE_SettleHook grcore_key_settle(const GRCORE_Key * key) {
  return GRCORE_KEY_HAS(key, settle) ? key->settle : NULL;
}
static inline const char * grcore_key_snapshot_identity(const GRCORE_Key * key) {
  return GRCORE_KEY_HAS(key, snapshot_identity) ? key->snapshot_identity : NULL;
}

/** @brief This build's identity (a digest of core's sources and flags): the
 *  snapshot identity of core's own key, and the stamp of its containers. */
GRCORE_INTERNAL_API const char * grcore_build_identity(void);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_CONTEXT_INTERNAL_H */
