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
 * @file group.h
 * @stability stable
 *
 * Context groups (AD-7).
 *
 * Only the host creates groups, and every context belongs to exactly one from
 * the moment it exists. A group holds the allocator and page provider its
 * contexts draw on, and a meter for what is charged to the group rather than
 * to any one context. Its ports and its shared byte regions (b/region.h) are
 * charged to that meter.
 *
 * The group's meter is a payer of its own (AD-13, AD-20): what group-level
 * code allocates or maps through the group's allocator and page provider,
 * and bytes a host library holds for several contexts at once and charges
 * with grcore_group_charge(), are on it and on no context's. It may have a
 * limit, which refuses an allocation, a mapping or a charge that would pass
 * it. Every entry that charges, releases or reads the meter, and setting its
 * limit, may be called from any thread, including one that owns no context,
 * and from several threads at once: the meter is updated with atomics, and a
 * charge is tested against the limit and made in one atomic step, so threads
 * racing for the last bytes under the limit never pass it together.
 *
 * Contexts of one group may be created and destroyed on different threads at
 * once. Destroying the group is the host's job, after every context is gone,
 * and needs quiescence: no create or destroy of a context of that group may be
 * running on any thread, or the count it checks can change under it.
 */

#ifndef GHOTI_IO_GRCORE_B_GROUP_H
#define GHOTI_IO_GRCORE_B_GROUP_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/allocator.h>
#include <ghoti.io/runtime-core/b/options.h>
#include <ghoti.io/runtime-core/b/page.h>
#include <ghoti.io/runtime-core/core.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A context group. Opaque. */
typedef struct GRCORE_Group GRCORE_Group;

/**
 * @brief Creates a group.
 *
 * @param allocator The base allocator for the group and its contexts, or NULL
 *   for the default. It must outlive the group and every context.
 * @param pages The base page provider, or NULL for the default. Same
 *   lifetime. A custom one needs a non-zero `page_size` and non-NULL `map` and
 *   `unmap`.
 * @param out_group Receives the group. Written only on success.
 * @return ::GRCORE_OK, ::GRCORE_ERR_INVALID for a NULL output or an unusable
 *   provider, or ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_group_create(const GRCORE_Allocator * allocator,
    const GRCORE_PageProvider * pages, GRCORE_Group ** out_group);

/**
 * @brief Destroys a group.
 *
 * @param group The group.
 * Refused exactly when ::grcore_group_busy is not ::GRCORE_GROUP_IDLE; read
 * it for the reason.
 *
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or a group that still
 *   has a hold (::grcore_group_hold), contexts, live ports (a port outlives its context for as long as
 *   anyone holds a reference to it), bytes charged with
 *   grcore_group_charge() and not released, a live shared region, or bytes
 *   in flight between contexts (b/charge.h); the group is then unchanged.
 */
GRCORE_API GRCORE_Result grcore_group_destroy(GRCORE_Group * group);

/**
 * @brief What may hold a group alive (RC-33).
 *
 * A host library takes a hold for something that names the group and must
 * not outlive it: a data block retained past the context that made it, a
 * program shared by the group's contexts, a task posted to run on one of
 * them.
 */
typedef enum GRCORE_GroupHold {
  GRCORE_GROUP_HOLD_DATA,    ///< A retained data block.
  GRCORE_GROUP_HOLD_PROGRAM, ///< A shared program.
  GRCORE_GROUP_HOLD_TASK,    ///< A posted task.
  GRCORE_GROUP_HOLD_KIND_COUNT
} GRCORE_GroupHold;

/**
 * @brief Why a group cannot be destroyed now: the first reason, in this
 *   order.
 */
typedef enum GRCORE_GroupBusy {
  GRCORE_GROUP_IDLE,             ///< Nothing: destroy would succeed.
  GRCORE_GROUP_BUSY_CONTEXTS,    ///< A context of it exists.
  GRCORE_GROUP_BUSY_PORTS,       ///< A port of it is referenced.
  GRCORE_GROUP_BUSY_CHARGED,     ///< Bytes from grcore_group_charge().
  GRCORE_GROUP_BUSY_REGIONS,     ///< A shared region of it lives.
  GRCORE_GROUP_BUSY_IN_FLIGHT,   ///< Bytes in flight between contexts.
  GRCORE_GROUP_BUSY_HOLD_DATA,   ///< A ::GRCORE_GROUP_HOLD_DATA hold.
  GRCORE_GROUP_BUSY_HOLD_PROGRAM,///< A ::GRCORE_GROUP_HOLD_PROGRAM hold.
  GRCORE_GROUP_BUSY_HOLD_TASK    ///< A ::GRCORE_GROUP_HOLD_TASK hold.
} GRCORE_GroupBusy;

/**
 * @brief Takes a hold on the group. Any thread.
 *
 * @param group The group.
 * @param kind What holds it.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a kind out of range,
 *   or a count at its maximum.
 */
GRCORE_API GRCORE_Result grcore_group_hold(GRCORE_Group * group, GRCORE_GroupHold kind);

/**
 * @brief Gives back a hold taken with ::grcore_group_hold. Any thread.
 *
 * @param group The group.
 * @param kind What held it.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a kind out of range,
 *   or no hold of that kind; nothing changes then.
 */
GRCORE_API GRCORE_Result grcore_group_unhold(GRCORE_Group * group, GRCORE_GroupHold kind);

/**
 * @brief How many holds of a kind the group has.
 *
 * @param group The group.
 * @param kind The kind.
 * @return The count; zero for NULL or a kind out of range.
 */
GRCORE_API uint64_t grcore_group_hold_count(const GRCORE_Group * group, GRCORE_GroupHold kind);

/**
 * @brief Why ::grcore_group_destroy would refuse the group now. A query; it
 *   changes nothing.
 *
 * @param group The group.
 * @return The first reason in ::GRCORE_GroupBusy's order, or
 *   ::GRCORE_GROUP_IDLE; ::GRCORE_GROUP_IDLE for NULL too.
 */
GRCORE_API GRCORE_GroupBusy grcore_group_busy(const GRCORE_Group * group);

/**
 * @brief A reason's name, for a diagnostic.
 *
 * @param busy The reason.
 * @return A static string, such as "contexts"; "unknown" for a value out of
 *   range.
 */
GRCORE_API const char * grcore_group_busy_name(GRCORE_GroupBusy busy);

/**
 * @brief How many contexts the group has.
 *
 * @param group The group.
 * @return The count; zero for NULL.
 */
GRCORE_API size_t grcore_group_context_count(const GRCORE_Group * group);

/**
 * @brief How many ports the group has: those created and not yet freed.
 *
 * @param group The group.
 * @return The count; zero for NULL.
 */
GRCORE_API size_t grcore_group_port_count(const GRCORE_Group * group);

/**
 * @brief The group's counting allocator: what group-level code allocates
 *   through, charged to the group.
 *
 * @param group The group.
 * @return An allocator owned by the group; NULL for NULL.
 */
GRCORE_API const GRCORE_Allocator * grcore_group_allocator(
    const GRCORE_Group * group);

/**
 * @brief The group's base allocator: the one ::grcore_group_create was given,
 *   uncounted.
 *
 * An allocation through it moves no meter, meets no limit and counts no
 * refusal. It is for memory whose charge the caller carries itself
 * (`b/charge.h`): a block that must outlive the context that pays for it
 * cannot come from the context's allocator, and one from
 * ::grcore_group_allocator would be on the group's meter as well.
 *
 * It is the host's object, not the group's: it is the same for the group's
 * whole life and stays valid after the group is destroyed, so a block may be
 * freed through it then. This call takes no lock, and it and the allocator may
 * be used from any thread.
 *
 * @param group The group.
 * @return The allocator given to ::grcore_group_create, or
 *   ::grcore_allocator_default when that was NULL; NULL for a NULL group and
 *   never otherwise.
 */
GRCORE_API const GRCORE_Allocator * grcore_group_base_allocator(
    const GRCORE_Group * group);

/**
 * @brief The group's counting page provider, charged to the group.
 *
 * @param group The group.
 * @return A provider owned by the group; NULL for NULL.
 */
GRCORE_API const GRCORE_PageProvider * grcore_group_page_provider(
    const GRCORE_Group * group);

/**
 * @brief Bytes currently charged to the group.
 *
 * @param group The group.
 * @return The byte count; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_in_use(const GRCORE_Group * group);

/**
 * @brief The most bytes ever charged to the group at once.
 *
 * @param group The group.
 * @return The high-water mark; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_peak(const GRCORE_Group * group);

/**
 * @brief Live blocks charged to the group (allocations and page mappings).
 *
 * @param group The group.
 * @return The count; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_blocks(const GRCORE_Group * group);

/**
 * @brief Charges the group's meter for bytes a host library holds on behalf
 *   of several of the group's contexts (a compiled module they share, say),
 *   so that they are counted once, on the group, and on no context.
 *
 * Refused like an allocation: if the charge would take the meter past the
 * group's limit nothing is charged and the refusal is counted. A charge adds
 * bytes, not a block. Any thread.
 *
 * @param group The group.
 * @param bytes The bytes to charge; zero charges nothing and succeeds.
 * @return ::GRCORE_OK, ::GRCORE_ERR_INVALID for NULL, or ::GRCORE_ERR_LIMIT
 *   when the limit refuses it (a limit's refusal is ::GRCORE_ERR_LIMIT
 *   throughout; ::GRCORE_ERR_OOM is the allocator failing).
 */
GRCORE_API GRCORE_Result grcore_group_charge(GRCORE_Group * group,
    uint64_t bytes);

/**
 * @brief Gives back bytes charged with grcore_group_charge(). Any thread.
 *
 * @param group The group.
 * @param bytes The bytes to release; zero releases nothing and succeeds.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or for more bytes
 *   than are charged and not yet released; nothing changes then.
 */
GRCORE_API GRCORE_Result grcore_group_release(GRCORE_Group * group,
    uint64_t bytes);

/**
 * @brief Bytes charged with grcore_group_charge() and not yet released. They
 *   are part of grcore_group_memory_in_use().
 *
 * @param group The group.
 * @return The byte count; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_charged(const GRCORE_Group * group);

/**
 * @brief Sets the group's memory limit: an allocation, mapping or charge that
 *   would take grcore_group_memory_in_use() past it is refused. A group has
 *   no reserve and no memory request; there is no run to stop, so the limit
 *   is a hard one. Lowering it below what is in use refuses every new charge
 *   until enough is given back, and takes nothing away. Any thread.
 *
 * @param group The group.
 * @param bytes The limit, or ::GRCORE_UNLIMITED (the default).
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL.
 */
GRCORE_API GRCORE_Result grcore_group_set_memory_limit(GRCORE_Group * group,
    uint64_t bytes);

/**
 * @brief The group's memory limit.
 *
 * @param group The group.
 * @return The limit; ::GRCORE_UNLIMITED if unset or `group` is NULL.
 */
GRCORE_API uint64_t grcore_group_memory_limit(const GRCORE_Group * group);

/**
 * @brief How many allocations, mappings and charges the group's limit has
 *   refused.
 *
 * @param group The group.
 * @return The count; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_refusals(const GRCORE_Group * group);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_GROUP_H */
