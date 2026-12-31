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
 * @file persistent.h
 * @stability stable
 *
 * The persistent-handle table (RC-6): how host code keeps a value of a
 * context's own heap past the callback that was given it.
 *
 * An entry holds one 64-bit value word, opaque here, in the codec its creator
 * named. The holder keeps a ::GRCORE_Persistent token, which names the entry
 * and nothing else. A live entry is a precise root of its context: the
 * collector reaches its word through ::grcore_context_enumerate_roots, after
 * the root sources, or through ::grcore_context_enumerate_persistent for a
 * collector that walks the sources itself, and may rewrite it (a moving collector), so a later
 * ::grcore_persistent_get returns the new word.
 *
 * **Tokens.** A token carries the entry's index and a generation drawn from a
 * per-context counter that only goes up from 1, so no token is valid twice and
 * the zero token names nothing. A token from another context fails the
 * generation check like any stale one.
 *
 * **Release and revoke.** The holder releases a token when it is done; the
 * slot is then reused under a new generation. The host may revoke one entry or
 * all of them: a revoked entry roots nothing and is not counted against the
 * limit, but keeps its slot as a tombstone, so the holder's token answers
 * ::GRCORE_PERSISTENT_REVOKED (and not "never existed") until the holder
 * releases it. A revoked token is refused by `get` and `set`.
 *
 * **Limit and memory.** The live entries are counted against the context's
 * limit (::grcore_options_set_persistent_limit, changeable on a live context
 * with ::grcore_context_set_persistent_limit, which never revokes). The table
 * is allocated through the context's allocator, so it is on the context's
 * memory meter.
 *
 * **Generations.** The table keeps a list of the entries created or set since
 * the collector last called ::grcore_persistent_age, and
 * ::grcore_context_enumerate_young_persistent visits only those, so a minor
 * collection need not visit the table. A full collection visits every live
 * entry through ::grcore_context_enumerate_roots and then ages.
 *
 * **Snapshots.** A context snapshot is refused while a live entry exists, and
 * a restore is refused into a context that has one: what a host holds names
 * a value of the heap the snapshot replaces. Revoked tombstones refuse
 * neither.
 *
 * **Threads.** Every call requires the caller to own the context
 * (b/context.h). A root visitor must not call the table.
 */

#ifndef GHOTI_IO_GRCORE_B_PERSISTENT_H
#define GHOTI_IO_GRCORE_B_PERSISTENT_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/roots.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A token for an entry of a context's persistent-handle table. */
typedef struct GRCORE_Persistent {
  uint64_t generation;  ///< Which use of the slot; never 0 for a token issued.
  uint32_t index;       ///< Which slot.
  uint32_t reserved;    ///< Zero.
} GRCORE_Persistent;

/** @brief What a token names now. */
typedef enum {
  GRCORE_PERSISTENT_LIVE = 0,  ///< A live entry.
  GRCORE_PERSISTENT_RELEASED,  ///< Released, never issued here, or the zero token.
  GRCORE_PERSISTENT_REVOKED    ///< Revoked by the host, not yet released.
} GRCORE_PersistentStatus;

/**
 * @brief Makes an entry holding `word`.
 *
 * @param context The context; owned by the caller and not being destroyed.
 * @param codec The codec `word` is decoded with when the entry is enumerated
 *   as a root (set as the root codec for its slot); NULL for the default.
 * @param word The value word.
 * @param out Receives the token. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL argument, a
 *   non-owner, a context being destroyed or an invalid codec;
 *   ::GRCORE_ERR_LIMIT at the limit or when the memory meter refused the
 *   table's growth; ::GRCORE_ERR_OOM for any other allocation failure. A
 *   refusal changes nothing.
 */
GRCORE_API GRCORE_Result grcore_persistent_create(GRCORE_Context * context,
    const GRCORE_ValueCodec * codec, uint64_t word, GRCORE_Persistent * out);

/**
 * @brief The word a live entry holds.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL argument, a non-owner
 *   or a token that is not live (see ::grcore_persistent_status).
 */
GRCORE_API GRCORE_Result grcore_persistent_get(GRCORE_Context * context,
    GRCORE_Persistent persistent, uint64_t * out_word);

/**
 * @brief Replaces the word a live entry holds. Never allocates.
 *
 * @return As ::grcore_persistent_get.
 */
GRCORE_API GRCORE_Result grcore_persistent_set(GRCORE_Context * context,
    GRCORE_Persistent persistent, uint64_t word);

/**
 * @brief Releases a live or revoked entry; its token is stale from here on.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL context, a non-owner
 *   or a token already released (or never issued here).
 */
GRCORE_API GRCORE_Result grcore_persistent_release(
    GRCORE_Context * context, GRCORE_Persistent persistent);

/**
 * @brief Revokes a live entry: it roots nothing and its token answers
 *   ::GRCORE_PERSISTENT_REVOKED until the holder releases it.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL context, a non-owner
 *   or a token that is not live.
 */
GRCORE_API GRCORE_Result grcore_persistent_revoke(
    GRCORE_Context * context, GRCORE_Persistent persistent);

/**
 * @brief Revokes every live entry.
 *
 * @param context The context; owned by the caller.
 * @return How many were revoked; 0 for NULL or a non-owner.
 */
GRCORE_API size_t grcore_persistent_revoke_all(GRCORE_Context * context);

/**
 * @brief What a token names now.
 *
 * @return The status; ::GRCORE_PERSISTENT_RELEASED for NULL or a non-owner.
 */
GRCORE_API GRCORE_PersistentStatus grcore_persistent_status(
    const GRCORE_Context * context, GRCORE_Persistent persistent);

/** @brief Live entries; 0 for NULL. */
GRCORE_API size_t grcore_persistent_live_count(const GRCORE_Context * context);

/** @brief Revoked tombstones not yet released; 0 for NULL. */
GRCORE_API size_t grcore_persistent_revoked_count(
    const GRCORE_Context * context);

/**
 * @brief Changes a live context's limit. A limit below the live count refuses
 *   new entries until enough are released; it revokes nothing.
 *
 * @param limit The limit; 0 for ::GRCORE_PERSISTENT_LIMIT_DEFAULT.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a non-owner;
 *   ::GRCORE_ERR_LIMIT past ::GRCORE_PERSISTENT_LIMIT_MAX.
 */
GRCORE_API GRCORE_Result grcore_context_set_persistent_limit(
    GRCORE_Context * context, uint32_t limit);

/** @brief The context's limit; ::GRCORE_PERSISTENT_LIMIT_DEFAULT for NULL. */
GRCORE_API uint32_t grcore_context_persistent_limit(
    const GRCORE_Context * context);

/**
 * @brief Visits, through `visitor->slot`, every live entry, with its codec as
 *   the root codec; the codec is NULL again on return.
 *
 * For a collector that walks the root sources one at a time (to decode each
 * by its source's codec) and therefore does not call
 * ::grcore_context_enumerate_roots: it calls this after the sources, or the
 * values only a persistent handle holds are freed. A visitor with no `slot`
 * callback is given nothing.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL argument or a
 *   non-owner.
 */
GRCORE_API GRCORE_Result grcore_context_enumerate_persistent(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor);

/**
 * @brief Visits, through `visitor->slot`, each live entry created or set
 *   since the last ::grcore_persistent_age, with its codec as the root codec.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL argument or a
 *   non-owner.
 */
GRCORE_API GRCORE_Result grcore_context_enumerate_young_persistent(
    GRCORE_Context * context, const GRCORE_RootVisitor * visitor);

/** @brief Entries on the young list (live or not); 0 for NULL. */
GRCORE_API size_t grcore_persistent_young_count(const GRCORE_Context * context);

/**
 * @brief Empties the young list: what the collector calls after a collection
 *   that visited every entry.
 *
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a non-owner.
 */
GRCORE_API GRCORE_Result grcore_persistent_age(GRCORE_Context * context);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_PERSISTENT_H
