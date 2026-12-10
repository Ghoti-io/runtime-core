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
 * @file charge.h
 * @stability stable
 *
 * External charges, and charges that move between contexts (RC-22, RC-32,
 * AD-20).
 *
 * **External bytes.** A host library that holds memory for one context
 * outside the context's allocator (a linear memory, a buffer it maps itself)
 * puts those bytes on the context's meter with
 * ::grcore_context_charge_external, so the context's budget counts them, and
 * takes them off with ::grcore_context_release_external. A charge is refused
 * exactly as an allocation is: past the budget it is served from the
 * reserve and posts the memory request, and past the reserve it is refused
 * with ::GRCORE_ERR_LIMIT, nothing charged and the refusal counted. A
 * context destroyed with external bytes still charged drops them with its
 * meter; the memory itself is the host's.
 *
 * **A charge that moves.** A buffer transferred from one context to another
 * keeps its bytes and changes its payer. ::grcore_charge_detach takes bytes
 * off a context's external charge and puts them on the group's meter as an
 * in-flight charge, in one step. ::grcore_charge_adopt charges them to the
 * receiving context and takes them off the group. ::grcore_charge_drop takes
 * them off the group when the buffer is freed in flight. At every instant
 * the bytes are charged to exactly one payer: one context's external charge,
 * or the group's in-flight total (::grcore_group_memory_in_flight).
 *
 * The in-flight hold is not limited: a detach never fails for the budget,
 * because the bytes were already charged and are only changing payer. An
 * adoption is refused like any charge, and a refused one stays in flight,
 * unchanged, for the caller to retry elsewhere or drop. A group is not
 * destroyed while anything is in flight.
 *
 * The context calls run on the context's owner thread only, as every call
 * that can post the memory request does. ::grcore_charge_drop runs on any
 * thread.
 */

#ifndef GHOTI_IO_GRCORE_B_CHARGE_H
#define GHOTI_IO_GRCORE_B_CHARGE_H

#include <ghoti.io/runtime-core/macros.h>
#include <ghoti.io/runtime-core/b/group.h>
#include <ghoti.io/runtime-core/b/context.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Bytes in flight between two contexts: a value the caller holds.
 *
 * Written by ::grcore_charge_detach. ::grcore_charge_adopt and
 * ::grcore_charge_drop take the bytes off the group and zero it, so the same
 * value cannot be adopted or dropped twice. Copying it does not copy the
 * charge; only one copy may be adopted or dropped.
 */
typedef struct GRCORE_InFlightCharge {
  GRCORE_Group * group; ///< The group holding the bytes; NULL once settled.
  uint64_t bytes;       ///< The bytes; zero once settled.
} GRCORE_InFlightCharge;

/**
 * @brief Charges bytes held outside the context's allocator to its meter.
 *
 * @param context The context, on its owner thread.
 * @param bytes The bytes; zero charges nothing and succeeds.
 * @return ::GRCORE_OK; ::GRCORE_ERR_LIMIT past the budget's reserve, with
 *   nothing charged; ::GRCORE_ERR_INVALID for NULL or a non-owner thread.
 */
GRCORE_API GRCORE_Result grcore_context_charge_external(
    GRCORE_Context * context, uint64_t bytes);

/**
 * @brief Takes bytes charged with ::grcore_context_charge_external off the
 *   context's meter.
 *
 * @param context The context, on its owner thread.
 * @param bytes The bytes; zero releases nothing and succeeds.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a non-owner thread,
 *   or more bytes than are charged; nothing changes then.
 */
GRCORE_API GRCORE_Result grcore_context_release_external(
    GRCORE_Context * context, uint64_t bytes);

/**
 * @brief The bytes charged with ::grcore_context_charge_external and not
 *   released or detached. They are part of ::grcore_context_memory_in_use.
 *
 * @param context The context.
 * @return The byte count; zero for NULL.
 */
GRCORE_API uint64_t grcore_context_memory_external(const GRCORE_Context * context);

/**
 * @brief Moves bytes of the context's external charge to its group's
 *   in-flight total, in one step.
 *
 * @param context The context, on its owner thread.
 * @param bytes The bytes, at most the context's external charge.
 * @param out Receives the in-flight charge. Written only on success.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL, a non-owner thread,
 *   or more bytes than the external charge; nothing changes then. Never
 *   refused for the budget.
 */
GRCORE_API GRCORE_Result grcore_charge_detach(GRCORE_Context * context,
    uint64_t bytes, GRCORE_InFlightCharge * out);

/**
 * @brief Charges an in-flight charge to the context, as an external charge,
 *   and takes it off the group.
 *
 * @param context The receiving context, on its owner thread.
 * @param charge The in-flight charge; zeroed on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_LIMIT when the context's budget refuses
 *   it, the charge staying in flight and unchanged; ::GRCORE_ERR_INVALID for
 *   NULL, a non-owner thread, a settled charge, or a context of another
 *   group.
 */
GRCORE_API GRCORE_Result grcore_charge_adopt(
    GRCORE_Context * context, GRCORE_InFlightCharge * charge);

/**
 * @brief Takes an in-flight charge off the group: the bytes were freed in
 *   flight. Any thread.
 *
 * @param charge The in-flight charge; zeroed on success.
 * @return ::GRCORE_OK, or ::GRCORE_ERR_INVALID for NULL or a settled charge.
 */
GRCORE_API GRCORE_Result grcore_charge_drop(GRCORE_InFlightCharge * charge);

/**
 * @brief The group's in-flight total. It is part of
 *   ::grcore_group_memory_in_use.
 *
 * @param group The group.
 * @return The byte count; zero for NULL.
 */
GRCORE_API uint64_t grcore_group_memory_in_flight(const GRCORE_Group * group);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_CHARGE_H */
