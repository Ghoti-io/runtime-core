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
#ifndef GHOTI_IO_GRCORE_B_COND_CLOCK_INTERNAL_H
#define GHOTI_IO_GRCORE_B_COND_CLOCK_INTERNAL_H

/*
 * Timed waits on a condition variable, measured on the monotonic clock on
 * every platform. A caller makes the condition with grcore_cond_init, takes a
 * deadline once with grcore_deadline, and then loops, under the mutex:
 *
 *   while (!condition && (left = grcore_deadline_left(deadline)) != 0) {
 *     grcore_cond_sleep(&cond, &mutex, left);
 *   }
 *
 * The deadline test in that loop is what says a timeout passed, never the
 * sleep: a sleep may end early for any reason, and the condition is tested
 * again each time round. How the sleep itself is timed (cond_clock.c) may
 * therefore differ by platform without changing what a timeout means.
 */

#include <ghoti.io/runtime-core/macros.h>

#include <pthread.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Initializes `cond` for grcore_cond_sleep. Returns 0, or the error number of
 *  the call that refused. */
int grcore_cond_init(pthread_cond_t * cond);

/** The monotonic time `ns` nanoseconds from now, in nanoseconds; UINT64_MAX,
 *  which never comes, when `ns` is that or the sum does not fit. */
uint64_t grcore_deadline(uint64_t ns);

/** Nanoseconds until `deadline`: 0 once it has passed, UINT64_MAX for the one
 *  that never comes. */
uint64_t grcore_deadline_left(uint64_t deadline);

/**
 * Sleeps on `cond`, whose mutex the caller holds, until it is signalled or
 * about `ns` nanoseconds pass (UINT64_MAX: no limit). It may return early.
 *
 * It does not fail. When the condition wait itself does, it lets the mutex go
 * and sleeps a short time by other means, so that the caller's loop neither
 * spins nor ends before its deadline.
 */
void grcore_cond_sleep(pthread_cond_t * cond, pthread_mutex_t * mutex, uint64_t ns);

/**
 * Tests only, as grcore_wait_test_hook (wait_internal.h) is: null, or called
 * with the mutex held in place of the condition wait. What it answers is taken
 * for what the condition wait answered (ETIMEDOUT, EINVAL, ...); 0 makes the
 * real wait. Set and cleared with `__atomic` builtins.
 */
typedef int (*GRCORE_CondHook)(uint64_t ns);
extern GRCORE_CondHook grcore_cond_test_hook;

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_COND_CLOCK_INTERNAL_H
