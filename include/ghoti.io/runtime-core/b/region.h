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
 * @file region.h
 * @stability stable
 *
 * Shared byte regions (RC-10, AD-7): memory that every member context of a
 * group may read and write at once, the backing of a shared buffer.
 *
 * **Owned by the group, counted by references.** Only the host creates a
 * region, and the new region has one reference, the host's. Each context
 * that uses it attaches it, which takes a reference of the context's own,
 * given back when the context detaches it or is destroyed. The region is
 * released when the last reference goes, on whatever thread drops it. A group
 * is not destroyed while a region of it lives.
 *
 * **It never moves.** A region is reserved at its maximum length when it is
 * created, so its base (::grcore_region_data) is fixed for its life and a
 * pointer into it stays valid while the holder keeps a reference. Through the
 * default page provider the reservation is address space only, and pages are
 * committed as the region grows. A group with a page provider of the host's
 * own maps the region whole at its maximum. The region is charged for its
 * length either way, not its reservation.
 *
 * **Length.** ::grcore_region_grow commits the new pages, charges the group
 * for them, and only then publishes the new length with a release store.
 * ::grcore_region_length reads it with an acquire load. So a reader that saw
 * a length may touch every byte below it. A region never shrinks.
 *
 * **Charged to the group.** The bytes are on the group's meter and on no
 * context's. Creating or growing past the group's limit is refused with
 * ::GRCORE_ERR_LIMIT and changes nothing.
 *
 * **External backing.** ::grcore_region_create_external registers memory the
 * host already owns, usable to its maximum, at a fixed address. Nothing is
 * charged; the host's `release` runs once, with the last reference.
 *
 * **Tokens.** ::grcore_region_token names a region by a number that is unique
 * in its group and never reissued, so a message between contexts can carry a
 * region without a pointer; ::grcore_region_from_token turns it back into a
 * reference while the region lives.
 *
 * **Access.** The region's bytes are shared: every load and store of them
 * goes through the primitives module (RC-11), never a plain C access.
 *
 * **Snapshots.** A context with an attached region refuses a snapshot and a
 * restore: shared memory is not part of one context's state.
 *
 * **Threads.** Create, retain, release, grow, the readers and the token calls
 * may be made from any thread. Attach and detach are a context's, made by its
 * owner thread.
 */

#ifndef GHOTI_IO_GRCORE_B_REGION_H
#define GHOTI_IO_GRCORE_B_REGION_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/group.h>
#include <ghoti.io/runtime-core/core.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A shared byte region. */
typedef struct GRCORE_Region GRCORE_Region;

/** @brief A region's name within its group; the zero token names nothing. */
typedef struct GRCORE_RegionToken {
  uint64_t id; ///< Unique in the group, never reissued; 0 is none.
} GRCORE_RegionToken;

/**
 * @brief Called once, with the last reference, for a region whose memory the
 *   host owns.
 *
 * @param user The `user` given at registration.
 * @param base The region's base.
 */
typedef void (*GRCORE_RegionReleaseFn)(void * user, void * base);

/**
 * @brief Creates a region of `length` bytes, growable to `max_length`.
 *
 * @param group The group that owns it.
 * @param length Its first length; may be 0. Zero-filled.
 * @param max_length The most it may grow to; at least `length` and not 0.
 * @param out_region Receives the region, with one reference.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a maximum below the
 *   length or of 0; ::GRCORE_ERR_LIMIT when the group's limit refuses the
 *   length; ::GRCORE_ERR_OOM when the memory cannot be had. Nothing is left
 *   behind on a failure.
 */
GRCORE_API GRCORE_Result grcore_region_create(GRCORE_Group * group,
    size_t length, size_t max_length, GRCORE_Region ** out_region);

/**
 * @brief Registers memory the host owns as a region. It must stay valid,
 *   readable and writable to `max_length` until `release` is called.
 *
 * @param group The group that owns the region.
 * @param base The memory; not NULL, and 8-byte aligned.
 * @param length Its first length.
 * @param max_length The most it may grow to; at least `length` and not 0.
 * @param release Called once with `user` and `base` when the last reference
 *   goes; may be NULL.
 * @param user Passed to `release`.
 * @param out_region Receives the region, with one reference.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a bad argument;
 *   ::GRCORE_ERR_OOM when the region's record cannot be had (`release` is not
 *   called then).
 */
GRCORE_API GRCORE_Result grcore_region_create_external(GRCORE_Group * group,
    void * base, size_t length, size_t max_length,
    GRCORE_RegionReleaseFn release, void * user, GRCORE_Region ** out_region);

/**
 * @brief Takes another reference. The caller must already hold one.
 *
 * @param region The region.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL.
 */
GRCORE_API GRCORE_Result grcore_region_retain(GRCORE_Region * region);

/**
 * @brief Drops a reference; the last one releases the region.
 *
 * @param region The region; NULL is accepted and does nothing.
 */
GRCORE_API void grcore_region_release(GRCORE_Region * region);

/**
 * @brief The region's base, fixed for its life.
 *
 * @param region The region.
 * @return The base; NULL for NULL.
 */
GRCORE_API void * grcore_region_data(const GRCORE_Region * region);

/**
 * @brief The region's length, read with acquire ordering: every byte below
 *   it may be touched.
 *
 * @param region The region.
 * @return The length; 0 for NULL.
 */
GRCORE_API size_t grcore_region_length(const GRCORE_Region * region);

/**
 * @brief The most the region may grow to.
 *
 * @param region The region.
 * @return The maximum; 0 for NULL.
 */
GRCORE_API size_t grcore_region_max_length(const GRCORE_Region * region);

/**
 * @brief Grows the region. Concurrent grows are serialized; a reader on
 *   another thread sees the old length or the new one, never a length whose
 *   bytes are not yet usable.
 *
 * @param region The region.
 * @param new_length The new length; not below the current one (equal is a
 *   no-op).
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL or a shrink;
 *   ::GRCORE_ERR_LIMIT past the maximum or when the group's limit refuses it;
 *   ::GRCORE_ERR_OOM when pages cannot be committed. The length is unchanged
 *   on every failure.
 */
GRCORE_API GRCORE_Result grcore_region_grow(GRCORE_Region * region,
    size_t new_length);

/**
 * @brief The region's token.
 *
 * @param region The region.
 * @return Its token; the zero token for NULL.
 */
GRCORE_API GRCORE_RegionToken grcore_region_token(const GRCORE_Region * region);

/**
 * @brief The live region a token names, with a new reference.
 *
 * @param group The group to look in.
 * @param token The token.
 * @param out_region Receives the region.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or a token that names
 *   no live region of this group.
 */
GRCORE_API GRCORE_Result grcore_region_from_token(GRCORE_Group * group,
    GRCORE_RegionToken token, GRCORE_Region ** out_region);

/**
 * @brief Regions of the group now alive.
 *
 * @param group The group.
 * @return The count; 0 for NULL.
 */
GRCORE_API size_t grcore_group_region_count(const GRCORE_Group * group);

/**
 * @brief Bytes the group's regions are charged for. They are part of
 *   ::grcore_group_memory_in_use.
 *
 * @param group The group.
 * @return The byte count; 0 for NULL.
 */
GRCORE_API uint64_t grcore_group_region_bytes(const GRCORE_Group * group);

/**
 * @brief Makes a context a member of a region, with a reference of its own.
 *   Attaching one already attached does nothing more. Owner thread.
 *
 * @param context The context.
 * @param region A region of the context's group.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for NULL, another group's region
 *   or a thread that does not own the context; ::GRCORE_ERR_OOM when the
 *   context's list cannot grow.
 */
GRCORE_API GRCORE_Result grcore_context_region_attach(GRCORE_Context * context,
    GRCORE_Region * region);

/**
 * @brief Gives back the context's reference to a region. Owner thread.
 *
 * @param context The context.
 * @param region The region.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a region not
 *   attached, or a thread that does not own the context.
 */
GRCORE_API GRCORE_Result grcore_context_region_detach(GRCORE_Context * context,
    GRCORE_Region * region);

/**
 * @brief How many regions a context has attached.
 *
 * @param context The context.
 * @return The count; 0 for NULL.
 */
GRCORE_API size_t grcore_context_region_count(const GRCORE_Context * context);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_REGION_H */
