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
 * Memory accounting: an atomic meter, and the counting allocator and page
 * provider that charge one (AD-13, AD-20). Private to the library.
 *
 * The structs hold plain integers, touched only through the `__atomic`
 * builtins, so that a C++ test can include this header.
 */

#ifndef GHOTI_IO_GRCORE_B_ACCOUNT_INTERNAL_H
#define GHOTI_IO_GRCORE_B_ACCOUNT_INTERNAL_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/allocator.h>
#include <ghoti.io/runtime-core/b/page.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A 64-bit word that `__atomic` builtins touch is 8-aligned on every target: an `int64_t` is only
 * 4-aligned on 32-bit x86, where such an access is atomic only when it does not straddle a cache line. */
#ifdef __cplusplus
#define GRCORE_ALIGN8 alignas(8)
#else
#define GRCORE_ALIGN8 _Alignas(8)
#endif

/* The same promise for a word reached through a pointer: the type says it, or clang takes a
 * `uint64_t *` on 32-bit x86 for 4-aligned and refuses the atomic through it. */
typedef uint64_t __attribute__((__aligned__(8))) GRCORE_AtomicWord64;

/** @brief What is charged: bytes in use, the high-water mark, live blocks. */
typedef struct GRCORE_Meter {
  GRCORE_ALIGN8 uint64_t in_use; ///< Bytes of payload currently held.
  GRCORE_ALIGN8 uint64_t peak;   ///< Greatest value `in_use` has had.
  GRCORE_ALIGN8 uint64_t blocks; ///< Live allocations and page mappings.
} GRCORE_Meter;

/**
 * @brief A counting allocator and page provider over a base pair, charging
 *   one meter. Must not move once initialised: its interfaces point at it.
 */
typedef struct GRCORE_Counting {
  GRCORE_Allocator allocator; ///< Counting; its ctx is this struct.
  GRCORE_PageProvider pages;  ///< Counting; same.
  const GRCORE_Allocator * base_allocator;
  const GRCORE_PageProvider * base_pages;
  GRCORE_Meter * meter;
  /* The memory budget (AD-21). Each is touched only through `__atomic`
   * builtins. An allocation that would take the meter past limit + reserve
   * is refused; one that leaves it past the limit sets the memory request
   * bit in `request_word`, if there is one. */
  GRCORE_ALIGN8 uint64_t limit;          ///< UINT64_MAX means no limit.
  GRCORE_ALIGN8 uint64_t reserve;        ///< Bytes allowed past the limit.
  GRCORE_ALIGN8 uint64_t refusals;       ///< Allocations refused for being past the reserve.
  GRCORE_AtomicWord64 * request_word; ///< The context's request word, or NULL.
} GRCORE_Counting;

/** @brief Zeroes a meter. */
void grcore_meter_init(GRCORE_Meter * meter);
/** @brief Bytes in use (relaxed load). */
uint64_t grcore_meter_in_use(const GRCORE_Meter * meter);
/** @brief High-water mark (relaxed load). */
uint64_t grcore_meter_peak(const GRCORE_Meter * meter);
/** @brief Live blocks (relaxed load). */
uint64_t grcore_meter_blocks(const GRCORE_Meter * meter);

/**
 * @brief Wires a counting pair over `base_allocator` and `base_pages`.
 *
 * @param counting The struct to fill, at its final address.
 * @param meter The meter to charge.
 * @param base_allocator The allocator to wrap; NULL for the default.
 * @param base_pages The provider to wrap; NULL for the default.
 */
void grcore_counting_init(GRCORE_Counting * counting, GRCORE_Meter * meter,
    const GRCORE_Allocator * base_allocator,
    const GRCORE_PageProvider * base_pages);

/**
 * @brief Sets the memory budget of a counting pair.
 *
 * @param counting The pair.
 * @param limit The budget in bytes; UINT64_MAX for none.
 * @param reserve How far past it an allocation is still served.
 */
void grcore_counting_set_limit(
    GRCORE_Counting * counting, uint64_t limit, uint64_t reserve);
/** @brief The budget (relaxed load). */
uint64_t grcore_counting_limit(const GRCORE_Counting * counting);
/** @brief The reserve (relaxed load). */
uint64_t grcore_counting_reserve(const GRCORE_Counting * counting);
/** @brief Allocations refused so far (relaxed load). */
uint64_t grcore_counting_refusals(const GRCORE_Counting * counting);

/**
 * @brief Charges bytes that are not an allocation to the pair's meter, tested
 *   against its budget and reserve as an allocation is and in the same atomic
 *   step. A charge adds no block.
 *
 * @return False, with nothing charged and the refusal counted, when it would
 *   pass them.
 */
bool grcore_counting_charge(GRCORE_Counting * counting, uint64_t bytes);
/**
 * @brief Charges bytes to the pair's meter whatever its budget: for bytes
 *   that are already charged elsewhere and are only changing payer (RC-32).
 *   Nothing is refused or counted as a refusal, and no memory request is
 *   posted.
 */
void grcore_counting_force(GRCORE_Counting * counting, uint64_t bytes);
/** @brief Takes bytes charged with grcore_counting_charge() off the meter. */
void grcore_counting_uncharge(GRCORE_Counting * counting, uint64_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GRCORE_B_ACCOUNT_INTERNAL_H */
