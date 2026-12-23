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
 * Timed waits on a condition variable (cond_clock_internal.h).
 *
 * POSIX: the condition is made on CLOCK_MONOTONIC and the sleep is
 * `pthread_cond_timedwait` with an absolute time on it.
 *
 * Windows (winpthreads): a condition accepts CLOCK_REALTIME only, so an
 * absolute deadline would move with every step of the system clock. The sleep
 * is `pthread_cond_timedwait_relative_np` instead, which hands Windows a
 * length and reads no clock. It counts whole milliseconds and may wake up to
 * a timer tick early, and the caller's loop then goes round again.
 */

/* pthread_condattr_setclock and clock_gettime are POSIX, and -std=c17 hides
 * them. */
#define _POSIX_C_SOURCE 200809L

#include <ghoti.io/runtime-core/macros.h>

#include "cond_clock_internal.h"

#include <ghoti.io/cutil/thread.h>

#include <errno.h>
#include <time.h>

#define NS_PER_S UINT64_C(1000000000)
#define NS_PER_MS UINT64_C(1000000)
/* How long to sleep in place of a condition wait that failed. */
#define FAILED_SLICE_NS UINT64_C(10000000)

GRCORE_CondHook grcore_cond_test_hook = NULL;

static uint64_t monotonic_now(void) {
  struct timespec now = {0, 0};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * NS_PER_S + (uint64_t)now.tv_nsec;
}

uint64_t grcore_deadline(uint64_t ns) {
  uint64_t now = monotonic_now();
  return ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
}

uint64_t grcore_deadline_left(uint64_t deadline) {
  if (deadline == UINT64_MAX) {
    return UINT64_MAX;
  }
  uint64_t now = monotonic_now();
  return now >= deadline ? 0 : deadline - now;
}

int grcore_cond_init(pthread_cond_t * cond) {
  pthread_condattr_t attr;
  int rc = pthread_condattr_init(&attr);
  if (rc != 0) {
    return rc;
  }
#ifndef _WIN32
  rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
  if (rc == 0) {
    rc = pthread_cond_init(cond, &attr);
  }
  pthread_condattr_destroy(&attr);
  return rc;
}

static struct timespec duration(uint64_t ns) {
  struct timespec t;
  t.tv_sec = (time_t)(ns / NS_PER_S);
  t.tv_nsec = (long)(ns % NS_PER_S);
  return t;
}

/* The condition wait, for at most `ns` (not UINT64_MAX). A long sleep is cut
 * to a day, which every `time_t` holds and Windows can count in milliseconds:
 * the caller goes round again. */
static int timed_wait(pthread_cond_t * cond, pthread_mutex_t * mutex, uint64_t ns) {
  const uint64_t day = UINT64_C(86400) * NS_PER_S;
  if (ns > day) {
    ns = day;
  }
#ifdef _WIN32
  /* Up to a whole millisecond, or the last fraction would not sleep at all. */
  struct timespec length = duration((ns + NS_PER_MS - 1u) / NS_PER_MS * NS_PER_MS);
  return pthread_cond_timedwait_relative_np(cond, mutex, &length);
#else
  struct timespec until = duration(monotonic_now() + ns);
  return pthread_cond_timedwait(cond, mutex, &until);
#endif
}

void grcore_cond_sleep(pthread_cond_t * cond, pthread_mutex_t * mutex, uint64_t ns) {
  GRCORE_CondHook hook = __atomic_load_n(&grcore_cond_test_hook, __ATOMIC_ACQUIRE);
  int rc = hook != NULL ? hook(ns) : 0;
  if (rc == 0) {
    rc = ns == UINT64_MAX ? pthread_cond_wait(cond, mutex) : timed_wait(cond, mutex, ns);
  }
  if (rc != 0 && rc != ETIMEDOUT) {
    /* Not nanosleep: under winpthreads it can return at once. */
    uint64_t slice = ns < FAILED_SLICE_NS ? ns : FAILED_SLICE_NS;
    pthread_mutex_unlock(mutex);
    gcu_thread_sleep((unsigned long)((slice + NS_PER_MS - 1u) / NS_PER_MS));
    pthread_mutex_lock(mutex);
  }
}
