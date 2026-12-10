/*
 * SPDX-License-Identifier: LGPL-3.0-only
 * Copyright (C) 2026 Corey Pennycuff
 */

/**
 * @file
 *
 * The replay-log reader and the replay itself under hostile bytes (RC-37).
 *
 * The first byte picks the mode:
 * - even: the rest is a whole log, read as a context's replay log. This is
 *   the container reader: prefix, record headers, every record type's shape,
 *   the stamp and the limits.
 * - odd: the harness writes a real prefix and stamp for this build, then the
 *   rest as records after them, so the reader accepts the stamp and a run
 *   follows the records: requests delivered at polls, host and engine reads,
 *   divergence and the finish. The seeds of this mode stay valid across
 *   builds, which the stamp of a whole log does not.
 *
 * A crash, a leak or undefined behavior is the failure; every refusal is an
 * answer.
 */

#include <ghoti.io/runtime-core/runtime-core.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const GRCORE_Key fuzz_key = GRCORE_KEY_INIT("fuzz.key", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, NULL, NULL, NULL, NULL, NULL, NULL);

static GRCORE_Context * make_context(GRCORE_Group * group) {
  GRCORE_Options * o = NULL;
  if (grcore_options_create(NULL, &o) != GRCORE_OK) {
    return NULL;
  }
  grcore_options_set_deterministic(o, true);
  GRCORE_Context * c = NULL;
  GRCORE_Result r = grcore_context_create(group, o, &c);
  grcore_options_destroy(o);
  return r == GRCORE_OK ? c : NULL;
}

/* A prefix and stamp this build accepts, from a recorder. */
static unsigned char * stamped(GRCORE_Group * group, size_t * out_size) {
  GRCORE_Context * c = make_context(group);
  GRCORE_Recorder * rec = NULL;
  unsigned char * copy = NULL;
  if (c != NULL && grcore_recorder_create(NULL, NULL, &rec) == GRCORE_OK &&
      grcore_recorder_set_identity(rec, "fuzz", NULL, 0) == GRCORE_OK &&
      grcore_context_record(c, rec) == GRCORE_OK) {
    const void * bytes = NULL;
    size_t size = 0;
    if (grcore_recorder_bytes(rec, &bytes, &size) == GRCORE_OK) {
      copy = malloc(size);
      if (copy != NULL) {
        memcpy(copy, bytes, size);
        *out_size = size;
      }
    }
    grcore_context_recorder_detach(c);
  }
  grcore_recorder_destroy(rec);
  if (c != NULL) {
    grcore_context_destroy(c);
  }
  return copy;
}

typedef struct Walk {
  unsigned steps;
} Walk;

/* A guest of 64 steps: each charges fuel and polls, and every eighth takes a
 * host result and an engine record from the log, as a wrapper would. */
static GRCORE_Step entry(GRCORE_Context * c, void * state) {
  Walk * w = state;
  while (w->steps < 64) {
    unsigned at = w->steps++;
    grcore_context_charge_fuel(c, 1 + at % 3);
    if (at % 8 == 7) {
      const void * bytes = NULL;
      size_t size = 0;
      (void)grcore_replay_host_result(c, at % 4, &bytes, &size);
      (void)grcore_replay_engine(c, &fuzz_key, &bytes, &size);
    }
    GRCORE_Verdict v = GRCORE_POLL(c);
    if (v == GRCORE_VERDICT_PAUSE) {
      return GRCORE_STEP_PAUSED;
    }
    if (v == GRCORE_VERDICT_UNWIND) {
      return GRCORE_STEP_UNWOUND;
    }
  }
  return GRCORE_STEP_FINISHED;
}

int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
  if (size == 0) {
    return 0;
  }
  bool records_only = (data[0] & 1) != 0;
  data++;
  size--;
  GRCORE_Group * group = NULL;
  if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK) {
    return 0;
  }
  grcore_group_seed(group, 1);
  unsigned char * built = NULL;
  const unsigned char * log = data;
  size_t log_size = size;
  if (records_only) {
    size_t head = 0;
    unsigned char * prefix = stamped(group, &head);
    if (prefix == NULL || size > SIZE_MAX - head) {
      free(prefix);
      grcore_group_destroy(group);
      return 0;
    }
    built = malloc(head + size + 1);
    if (built == NULL) {
      free(prefix);
      grcore_group_destroy(group);
      return 0;
    }
    memcpy(built, prefix, head);
    if (size != 0) {
      memcpy(built + head, data, size);
    }
    free(prefix);
    log = built;
    log_size = head + size;
  }
  GRCORE_Context * c = make_context(group);
  if (c != NULL) {
    /* Small caps, so that the fuzzer meets them. */
    GRCORE_RecorderLimits limits = {1u << 20, 1u << 16, 4096};
    const char * what = NULL;
    GRCORE_Result r = grcore_context_replay(
        c, log, log_size, &limits, "fuzz", NULL, 0, &what);
    if (r == GRCORE_OK) {
      Walk walk = {0};
      GRCORE_Outcome out = GRCORE_OUTCOME_FINISHED;
      GRCORE_Result run = grcore_run(c, entry, &walk, &out);
      for (int resumes = 0; run == GRCORE_OK && out == GRCORE_OUTCOME_PAUSED &&
          resumes < 128; resumes++) {
        GRCORE_Position pos;
        (void)grcore_context_position(c, &pos);
        run = grcore_resume(c, &out);
      }
      (void)grcore_replay_finish(c);
      (void)grcore_replay_divergence(c, &what);
    } else if (what == NULL) {
      abort(); /* every refusal names what it refused */
    }
    grcore_context_destroy(c);
  }
  free(built);
  grcore_group_destroy(group);
  return 0;
}
