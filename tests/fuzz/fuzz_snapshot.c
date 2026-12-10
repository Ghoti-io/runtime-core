/*
 * SPDX-License-Identifier: LGPL-3.0-only
 * Copyright (C) 2026 Corey Pennycuff
 */

/**
 * @file
 *
 * A context snapshot's bytes and their restore under hostile input (RC-17,
 * RC-46).
 *
 * The first byte picks the mode:
 * - even: the rest is a whole container, read by grcore_snapshot_from_bytes.
 *   This is the container reader: prefix, core section, blob framing.
 * - odd: the harness writes a real prefix for this build (taken from a
 *   snapshot of an empty context), then the rest as the core section and the
 *   blobs, with one substitution: a blob whose identity length is 0xFF gets
 *   this build's identity instead. So the container is accepted and the
 *   blobs reach their keys: the guest stack's reader of frames and
 *   continuation records, and a test key that reads counted values. The seeds
 *   of this mode stay valid across builds, which a whole container does not.
 *
 * A snapshot that is read is restored into a fresh context with two engines
 * ("fuzz-a" and "fuzz-b") and the test key, then the context is destroyed. A
 * crash, a leak or undefined behavior is the failure; every refusal is an
 * answer.
 */

#include <ghoti.io/runtime-core/runtime-core.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const GRCORE_EngineDescriptor engine_a = GRCORE_ENGINE_DESCRIPTOR_INIT("fuzz-a",
    NULL, NULL, NULL, {NULL, NULL, NULL}, {0, 0, 0}, NULL, NULL, NULL, NULL);
static const GRCORE_EngineDescriptor engine_b = GRCORE_ENGINE_DESCRIPTOR_INIT("fuzz-b",
    NULL, NULL, NULL, {NULL, NULL, NULL}, {0, 0, 0}, NULL, NULL, NULL, NULL);

typedef struct Values {
  uint64_t sum;
  uint32_t count;
} Values;

static GRCORE_Result values_snapshot(
    GRCORE_Context * c, void * v, GRCORE_SnapshotWriter * w) {
  (void)c;
  (void)v;
  return grcore_snapshot_writer_u32(w, 0);
}

static GRCORE_Result values_restore(GRCORE_Context * c, void * v,
    GRCORE_SnapshotReader * r, void * env, GRCORE_RestoreMode mode) {
  (void)c;
  (void)env;
  Values * values = v;
  uint32_t n = 0;
  uint64_t sum = 0;
  GRCORE_Result res = grcore_snapshot_reader_u32(r, &n);
  for (uint32_t i = 0; res == GRCORE_OK && i < n; i++) {
    uint64_t x = 0;
    res = grcore_snapshot_reader_u64(r, &x);
    sum += x;
  }
  const char * text = NULL;
  if (res == GRCORE_OK && grcore_snapshot_reader_remaining(r) != 0) {
    res = grcore_snapshot_reader_string(r, &text, NULL);
  }
  if (res == GRCORE_OK && grcore_snapshot_reader_remaining(r) != 0) {
    grcore_snapshot_reader_fail(r, "bytes after the values");
    res = GRCORE_ERR_CORRUPT;
  }
  if (res == GRCORE_OK && mode == GRCORE_RESTORE_APPLY) {
    values->sum = sum + (text != NULL ? strlen(text) : 0);
    values->count = n;
  }
  return res;
}

static GRCORE_Result values_settle(
    GRCORE_Context * c, void * v, void * env, GRCORE_SettleMode mode) {
  (void)c;
  (void)env;
  if (mode == GRCORE_SETTLE_ABANDON) {
    Values * values = v;
    values->sum = 0;
    values->count = 0;
  }
  return GRCORE_OK;
}

static const GRCORE_Key values_key = GRCORE_KEY_INIT("fuzz.values", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, NULL, NULL, values_snapshot, values_restore, values_settle, "fuzz.values 1");

static GRCORE_Step entry(GRCORE_Context * c, void * state) {
  (void)c;
  (void)state;
  return GRCORE_STEP_FINISHED;
}

/* A context with the destination's keys: the guest stack (through the two
 * engines) and the values key. */
static GRCORE_Context * destination(GRCORE_Group * group, Values * values) {
  GRCORE_Options * o = NULL;
  if (grcore_options_create(NULL, &o) != GRCORE_OK) {
    return NULL;
  }
  /* A small depth and memory budget, so that the fuzzer meets them. */
  grcore_options_set_guest_depth(o, 64);
  grcore_options_set_memory_bytes(o, 1u << 22);
  GRCORE_Context * c = NULL;
  GRCORE_Result r = grcore_context_create(group, o, &c);
  grcore_options_destroy(o);
  if (r != GRCORE_OK) {
    return NULL;
  }
  GRCORE_EngineId id;
  if (grcore_engine_register(c, &engine_a, &id) != GRCORE_OK ||
      grcore_engine_register(c, &engine_b, &id) != GRCORE_OK ||
      grcore_context_register(c, &values_key, values) != GRCORE_OK) {
    grcore_context_destroy(c);
    return NULL;
  }
  return c;
}

/* This build's prefix: a snapshot of a context with no hooked key is the
 * prefix, the core section and a count of zero. */
static unsigned char * real_prefix(GRCORE_Group * group, size_t * out_size,
    const unsigned char ** out_build, size_t * out_build_size) {
  GRCORE_Context * c = NULL;
  unsigned char * copy = NULL;
  if (grcore_context_create(group, NULL, &c) != GRCORE_OK) {
    return NULL;
  }
  GRCORE_Snapshot * s = NULL;
  if (grcore_context_snapshot(c, NULL, &s) == GRCORE_OK) {
    size_t size = 0;
    const unsigned char * b = grcore_snapshot_bytes(s, &size);
    size_t head = size - 45 - 4;
    copy = malloc(head);
    if (copy != NULL) {
      memcpy(copy, b, head);
      size_t producer = copy[12];
      *out_build_size = copy[13 + producer];
      *out_build = copy + 14 + producer;
      *out_size = head;
    }
    grcore_snapshot_release(s);
  }
  grcore_context_destroy(c);
  return copy;
}

/* Appends the body to `out` with the identity substitution: it walks the
 * blob framing as far as it is well formed and copies the rest as it is. */
static size_t splice(unsigned char * out, const unsigned char * body, size_t size,
    const unsigned char * build, size_t build_size) {
  size_t o = 0, at = 0;
  size_t head = size < 45 + 4 ? size : 45 + 4;
  memcpy(out, body, head);
  o += head;
  at += head;
  if (head == 45 + 4) {
    uint32_t count = (uint32_t)body[45] | (uint32_t)body[46] << 8 |
        (uint32_t)body[47] << 16 | (uint32_t)body[48] << 24;
    for (uint32_t i = 0; i < count && size - at >= 2; i++) {
      size_t name = (size_t)body[at] | (size_t)body[at + 1] << 8;
      if (size - at < 2 + name + 1) {
        break;
      }
      memcpy(out + o, body + at, 2 + name);
      o += 2 + name;
      at += 2 + name;
      if (body[at] == 0xFF) {
        out[o++] = (unsigned char)build_size;
        memcpy(out + o, build, build_size);
        o += build_size;
        at += 1;
      } else {
        size_t identity = body[at];
        if (size - at < 1 + identity) {
          break;
        }
        memcpy(out + o, body + at, 1 + identity);
        o += 1 + identity;
        at += 1 + identity;
      }
      if (size - at < 8) {
        break;
      }
      uint64_t length = 0;
      for (int k = 7; k >= 0; k--) {
        length = length << 8 | body[at + (size_t)k];
      }
      size_t take = length > size - at - 8 ? size - at - 8 : (size_t)length;
      memcpy(out + o, body + at, 8 + take);
      o += 8 + take;
      at += 8 + take;
    }
  }
  memcpy(out + o, body + at, size - at);
  return o + (size - at);
}

int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
  if (size == 0) {
    return 0;
  }
  bool body = (data[0] & 1) != 0;
  data++;
  size--;
  GRCORE_Group * group = NULL;
  if (grcore_group_create(NULL, NULL, &group) != GRCORE_OK) {
    return 0;
  }
  unsigned char * built = NULL;
  const unsigned char * bytes = data;
  size_t byte_count = size;
  if (body) {
    size_t head = 0, build_size = 0;
    const unsigned char * build = NULL;
    unsigned char * prefix = real_prefix(group, &head, &build, &build_size);
    /* Each substitution adds at most the identity's length. */
    size_t room = size / 12 * build_size + size;
    if (prefix == NULL || room > SIZE_MAX - head - 1) {
      free(prefix);
      grcore_group_destroy(group);
      return 0;
    }
    built = malloc(head + room + 1);
    if (built == NULL) {
      free(prefix);
      grcore_group_destroy(group);
      return 0;
    }
    memcpy(built, prefix, head);
    byte_count = head + splice(built + head, data, size, build, build_size);
    free(prefix);
    bytes = built;
  }
  GRCORE_Snapshot * s = NULL;
  const char * reason = NULL;
  if (grcore_snapshot_from_bytes(bytes, byte_count, NULL, &s, &reason) == GRCORE_OK) {
    Values values = {0, 0};
    GRCORE_Context * c = destination(group, &values);
    if (c != NULL) {
      GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(NULL, NULL, entry, NULL, "fuzz");
      if (grcore_context_restore(c, s, &env) == GRCORE_OK) {
        /* A restored context takes a snapshot again: what was accepted must
         * be a state this build can write. */
        GRCORE_Snapshot * again = NULL;
        if (grcore_context_snapshot(c, NULL, &again) == GRCORE_OK) {
          grcore_snapshot_release(again);
        }
      } else {
        GRCORE_SnapshotFailure f;
        (void)grcore_context_snapshot_failure(c, &f);
      }
      grcore_context_destroy(c);
    }
    grcore_snapshot_release(s);
  }
  free(built);
  grcore_group_destroy(group);
  return 0;
}
