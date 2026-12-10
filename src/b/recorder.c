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
 * @file recorder.c
 *
 * Record and replay (recorder.h): the log's container, the writer, the
 * reader, and the poll's two hooks.
 *
 * The container, all integers little-endian:
 *
 *     prefix  "GRCLOG\0\1" | kind u16 (1) | version u16 (1) |
 *             producer length u8 | producer
 *     record  type u8 | record version u8 (1) | payload length u32 | payload
 *
 *     position  fuel u64 | function u64 | offset u64 | engine u32  (28 bytes)
 *     STAMP     major u16 | minor u16 | patch u16 | build id length u8 |
 *               build id | engine length u8 | engine |
 *               identity length u16 | identity
 *     REQUEST   position | word u64 | overflow words u32 | words u64...
 *     HOST      position | tag u32 | bytes
 *     ENGINE    position | key name length u8 (not 0) | key name | bytes
 *
 * The STAMP is the first record and only the first.
 */

#include <ghoti.io/runtime-core/macros.h>

#include "context_internal.h"
#include "../a/guest_internal.h"

#include <ghoti.io/runtime-core/a/stack.h>
#include <ghoti.io/runtime-core/b/recorder.h>
#include <ghoti.io/runtime-core/libver.h>

#include <internal/grcore_build_id.h>

#include <stdint.h>
#include <string.h>

#define MAGIC "GRCLOG\0\1"
#define MAGIC_SIZE 8
#define KIND_REPLAY_LOG 1
#define FORMAT_VERSION 1
#define RECORD_VERSION 1
#define PRODUCER "ghoti.io runtime-core " GRCORE_VERSION_STRING
#define HEADER_SIZE 6
#define POSITION_SIZE 28

enum {
  REC_STAMP = 1,
  REC_REQUEST = 2,
  REC_HOST = 3,
  REC_ENGINE = 4,
};

#define DEFAULT_LOG_BYTES (UINT64_C(64) << 20)
#define DEFAULT_RECORD_BYTES (UINT64_C(16) << 20)
#define DEFAULT_RECORDS (UINT64_C(16) << 20)

#define WORD_BIT(k) (UINT64_C(1) << (k))
#define OVERFLOW_SIGNAL WORD_BIT(63)
/* The requests a log carries: everything but the derived kinds and the
 * overflow signal, which says only that the overflow words have something. */
#define POSTABLE \
  (~(WORD_BIT(GRCORE_REQUEST_FUEL) | WORD_BIT(GRCORE_REQUEST_MEMORY) | OVERFLOW_SIGNAL))
#define TERMINATE_BIT WORD_BIT(GRCORE_REQUEST_TERMINATE)

struct GRCORE_Recorder {
  GRCORE_Allocator allocator;
  GRCORE_RecorderLimits limits;
  unsigned char * buf;
  size_t len;
  size_t cap;
  uint64_t records;
  char engine[256];
  size_t engine_len;
  bool engine_set;
  unsigned char * identity;
  size_t identity_size;
  GRCORE_Context * attached;
  bool ended;
};

/* ---- Little-endian bytes ------------------------------------------------ */

static unsigned char * put_u8(unsigned char * p, uint8_t v) {
  *p = v;
  return p + 1;
}

static unsigned char * put_u16(unsigned char * p, uint16_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
  return p + 2;
}

static unsigned char * put_u32(unsigned char * p, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    p[i] = (unsigned char)(v >> (8 * i));
  }
  return p + 4;
}

static unsigned char * put_u64(unsigned char * p, uint64_t v) {
  for (int i = 0; i < 8; i++) {
    p[i] = (unsigned char)(v >> (8 * i));
  }
  return p + 8;
}

static unsigned char * put_bytes(unsigned char * p, const void * b, size_t n) {
  if (n != 0) {
    memcpy(p, b, n);
  }
  return p + n;
}

static uint16_t get_u16(const unsigned char * p) {
  return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

static uint32_t get_u32(const unsigned char * p) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static uint64_t get_u64(const unsigned char * p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) {
    v = v << 8 | p[i];
  }
  return v;
}

static unsigned char * put_position(unsigned char * p, const GRCORE_Position * pos) {
  p = put_u64(p, pos->fuel_used);
  p = put_u64(p, pos->function);
  p = put_u64(p, pos->offset);
  return put_u32(p, pos->engine);
}

static GRCORE_Position get_position(const unsigned char * p) {
  GRCORE_Position pos;
  memset(&pos, 0, sizeof pos);
  pos.fuel_used = get_u64(p);
  pos.function = get_u64(p + 8);
  pos.offset = get_u64(p + 16);
  pos.engine = get_u32(p + 24);
  return pos;
}

static bool same_position(const GRCORE_Position * a, const GRCORE_Position * b) {
  return a->fuel_used == b->fuel_used && a->function == b->function &&
      a->offset == b->offset && a->engine == b->engine;
}

/* ---- Limits -------------------------------------------------------------- */

static GRCORE_RecorderLimits limits_of(const GRCORE_RecorderLimits * given) {
  GRCORE_RecorderLimits l = {DEFAULT_LOG_BYTES, DEFAULT_RECORD_BYTES, DEFAULT_RECORDS};
  if (given != NULL) {
    if (given->log_bytes != 0) {
      l.log_bytes = given->log_bytes;
    }
    if (given->record_bytes != 0) {
      l.record_bytes = given->record_bytes;
    }
    if (given->records != 0) {
      l.records = given->records;
    }
  }
  return l;
}

/* ---- Where a run is ------------------------------------------------------ */

static GRCORE_Position here(const GRCORE_Context * c) {
  GRCORE_Position pos;
  memset(&pos, 0, sizeof pos);
  pos.fuel_used = c->fuel_used;
  const GRCORE_Stack * stack = grcore_context_stack(c);
  if (stack != NULL && stack->top != 0) {
    GRCORE_FrameRef top = {stack->top};
    GRCORE_PollIdentity id;
    if (grcore_stack_identity(stack, top, &id) == GRCORE_OK) {
      pos.function = id.function;
      pos.offset = id.offset;
      pos.engine = id.engine;
    }
  }
  return pos;
}

GRCORE_Result grcore_context_position(
    const GRCORE_Context * context, GRCORE_Position * out_position) {
  if (context == NULL || out_position == NULL ||
      !grcore_context_guest_state_readable(context)) {
    return GRCORE_ERR_INVALID;
  }
  *out_position = here(context);
  return GRCORE_OK;
}

/* ---- The recorder -------------------------------------------------------- */

GRCORE_Result grcore_recorder_create(const GRCORE_Allocator * allocator,
    const GRCORE_RecorderLimits * limits, GRCORE_Recorder ** out_recorder) {
  if (out_recorder == NULL) {
    return GRCORE_ERR_INVALID;
  }
  const GRCORE_Allocator * a = allocator != NULL ? allocator : grcore_allocator_default();
  GRCORE_Recorder * r = a->malloc_fn(a->ctx, sizeof *r);
  if (r == NULL) {
    return GRCORE_ERR_OOM;
  }
  memset(r, 0, sizeof *r);
  r->allocator = *a;
  r->limits = limits_of(limits);
  *out_recorder = r;
  return GRCORE_OK;
}

void grcore_recorder_destroy(GRCORE_Recorder * recorder) {
  if (recorder == NULL) {
    return;
  }
  const GRCORE_Allocator * a = &recorder->allocator;
  a->free_fn(a->ctx, recorder->buf);
  a->free_fn(a->ctx, recorder->identity);
  a->free_fn(a->ctx, recorder);
}

GRCORE_Result grcore_recorder_set_identity(GRCORE_Recorder * recorder,
    const char * engine, const void * identity, size_t size) {
  if (recorder == NULL || engine == NULL || recorder->attached != NULL ||
      recorder->len != 0 || (identity == NULL && size != 0) || size > UINT16_MAX) {
    return GRCORE_ERR_INVALID;
  }
  size_t n = strlen(engine);
  if (n == 0 || n > 255) {
    return GRCORE_ERR_INVALID;
  }
  unsigned char * copy = NULL;
  if (size != 0) {
    copy = recorder->allocator.malloc_fn(recorder->allocator.ctx, size);
    if (copy == NULL) {
      return GRCORE_ERR_OOM;
    }
    memcpy(copy, identity, size);
  }
  recorder->allocator.free_fn(recorder->allocator.ctx, recorder->identity);
  recorder->identity = copy;
  recorder->identity_size = size;
  memcpy(recorder->engine, engine, n);
  recorder->engine_len = n;
  recorder->engine_set = true;
  return GRCORE_OK;
}

GRCORE_Result grcore_recorder_bytes(const GRCORE_Recorder * recorder,
    const void ** out_bytes, size_t * out_size) {
  if (recorder == NULL || out_bytes == NULL || out_size == NULL || recorder->len == 0) {
    return GRCORE_ERR_INVALID;
  }
  *out_bytes = recorder->buf;
  *out_size = recorder->len;
  return GRCORE_OK;
}

bool grcore_recorder_ended(const GRCORE_Recorder * recorder) {
  return recorder != NULL && recorder->ended;
}

/* Room for `n` more bytes, under the log cap. Ends the recording when there
 * is none: nothing partial is ever written. */
static GRCORE_Result reserve(GRCORE_Recorder * r, size_t n) {
  if (r->ended) {
    return GRCORE_ERR_LIMIT;
  }
  if (n > r->limits.log_bytes || r->len > r->limits.log_bytes - n) {
    r->ended = true;
    return GRCORE_ERR_LIMIT;
  }
  if (r->len + n > r->cap) {
    size_t cap = r->cap == 0 ? 256 : r->cap;
    while (cap < r->len + n) {
      cap = cap > SIZE_MAX / 2 ? r->len + n : cap * 2;
    }
    unsigned char * grown = r->allocator.realloc_fn(r->allocator.ctx, r->buf, cap);
    if (grown == NULL) {
      r->ended = true;
      return GRCORE_ERR_OOM;
    }
    r->buf = grown;
    r->cap = cap;
  }
  return GRCORE_OK;
}

/* Starts a record of `payload` bytes and returns where its payload goes, or
 * NULL with the refusal in `*out_result`. */
static unsigned char * begin_record(GRCORE_Recorder * r, uint8_t type,
    size_t payload, GRCORE_Result * out_result) {
  if (r->ended) {
    *out_result = GRCORE_ERR_LIMIT;
    return NULL;
  }
  if (payload > r->limits.record_bytes || payload > UINT32_MAX ||
      r->records >= r->limits.records) {
    r->ended = true;
    *out_result = GRCORE_ERR_LIMIT;
    return NULL;
  }
  GRCORE_Result res = reserve(r, HEADER_SIZE + payload);
  if (res != GRCORE_OK) {
    *out_result = res;
    return NULL;
  }
  unsigned char * p = r->buf + r->len;
  p = put_u8(p, type);
  p = put_u8(p, RECORD_VERSION);
  p = put_u32(p, (uint32_t)payload);
  r->len += HEADER_SIZE + payload;
  r->records++;
  *out_result = GRCORE_OK;
  return p;
}

static GRCORE_Result write_prefix_and_stamp(GRCORE_Recorder * r) {
  size_t producer = sizeof PRODUCER - 1;
  size_t prefix = MAGIC_SIZE + 2 + 2 + 1 + producer;
  GRCORE_Result res = reserve(r, prefix);
  if (res != GRCORE_OK) {
    return res;
  }
  unsigned char * p = r->buf;
  p = put_bytes(p, MAGIC, MAGIC_SIZE);
  p = put_u16(p, KIND_REPLAY_LOG);
  p = put_u16(p, FORMAT_VERSION);
  p = put_u8(p, (uint8_t)producer);
  put_bytes(p, PRODUCER, producer);
  r->len = prefix;

  size_t id = sizeof GRCORE_BUILD_ID - 1;
  size_t payload = 6 + 1 + id + 1 + r->engine_len + 2 + r->identity_size;
  p = begin_record(r, REC_STAMP, payload, &res);
  if (p == NULL) {
    return res;
  }
  p = put_u16(p, GRCORE_VERSION_MAJOR);
  p = put_u16(p, GRCORE_VERSION_MINOR);
  p = put_u16(p, GRCORE_VERSION_PATCH);
  p = put_u8(p, (uint8_t)id);
  p = put_bytes(p, GRCORE_BUILD_ID, id);
  p = put_u8(p, (uint8_t)r->engine_len);
  p = put_bytes(p, r->engine, r->engine_len);
  p = put_u16(p, (uint16_t)r->identity_size);
  put_bytes(p, r->identity, r->identity_size);
  return GRCORE_OK;
}

/* ---- Attaching ------------------------------------------------------------ */

bool grcore_context_replaying(const GRCORE_Context * context) {
  return __atomic_load_n(&context->recorder_mode, __ATOMIC_ACQUIRE) ==
      GRCORE_RECORDER_REPLAY;
}

static bool attachable(const GRCORE_Context * c) {
  return c != NULL && grcore_context_owned_by_caller(c) && !c->tearing_down &&
      c->deterministic && c->run_epoch == 0 &&
      c->config == GRCORE_CONFIG_PARKED_OUTSIDE &&
      c->recorder_mode == GRCORE_RECORDER_OFF;
}

GRCORE_Result grcore_context_record(
    GRCORE_Context * context, GRCORE_Recorder * recorder) {
  if (!attachable(context) || recorder == NULL || recorder->attached != NULL ||
      !recorder->engine_set || recorder->len != 0 || recorder->ended) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result res = write_prefix_and_stamp(recorder);
  if (res != GRCORE_OK) {
    return res;
  }
  recorder->attached = context;
  context->recorder = recorder;
  __atomic_store_n(&context->recorder_mode, GRCORE_RECORDER_RECORD, __ATOMIC_RELEASE);
  return GRCORE_OK;
}

static void clear_replay(GRCORE_Context * c) {
  c->replay_log = NULL;
  c->replay_size = 0;
  c->replay_at = 0;
  c->replay_left = 0;
  c->replay_wake_at = 0;
  c->replay_armed = false;
}

static void detach(GRCORE_Context * c) {
  if (c->recorder != NULL) {
    c->recorder->attached = NULL;
    c->recorder = NULL;
  }
  clear_replay(c);
  __atomic_store_n(&c->recorder_mode, GRCORE_RECORDER_OFF, __ATOMIC_RELEASE);
}

GRCORE_Result grcore_context_recorder_detach(GRCORE_Context * context) {
  if (context == NULL || !grcore_context_owned_by_caller(context) ||
      (context->config != GRCORE_CONFIG_PARKED_OUTSIDE &&
          context->config != GRCORE_CONFIG_PAUSED)) {
    return GRCORE_ERR_INVALID;
  }
  detach(context);
  return GRCORE_OK;
}

void grcore_context_recorder_teardown(GRCORE_Context * context) {
  detach(context);
}

GRCORE_RecorderMode grcore_context_recorder_mode(const GRCORE_Context * context) {
  return context == NULL
      ? GRCORE_RECORDER_OFF
      : (GRCORE_RecorderMode)__atomic_load_n(&context->recorder_mode, __ATOMIC_ACQUIRE);
}

/* ---- Reading a log -------------------------------------------------------- */

/* A record, as the reader found it. */
typedef struct Record {
  uint8_t type;
  const unsigned char * payload;
  uint32_t size;
} Record;

/* The record at `at`, which the whole-log check has already accepted. */
static Record record_at(const unsigned char * log, size_t at) {
  Record r = {log[at], log + at + HEADER_SIZE, get_u32(log + at + 2)};
  return r;
}

static size_t prefix_size(const unsigned char * log) {
  return MAGIC_SIZE + 2 + 2 + 1 + log[MAGIC_SIZE + 4];
}

/* Checks one record's payload against its type's shape. */
static bool payload_valid(uint8_t type, const unsigned char * p, uint32_t n) {
  switch (type) {
    case REC_STAMP: {
      if (n < 6 + 1) {
        return false;
      }
      size_t at = 6;
      size_t id = p[at++];
      if (n - at < id + 1) {
        return false;
      }
      at += id;
      size_t engine = p[at++];
      if (n - at < engine + 2) {
        return false;
      }
      at += engine;
      size_t identity = get_u16(p + at);
      at += 2;
      return n - at == identity;
    }
    case REC_REQUEST: {
      if (n < POSITION_SIZE + 8 + 4) {
        return false;
      }
      uint32_t words = get_u32(p + POSITION_SIZE + 8);
      return (n - (POSITION_SIZE + 8 + 4)) / 8 == words &&
          (n - (POSITION_SIZE + 8 + 4)) % 8 == 0;
    }
    case REC_HOST:
      return n >= POSITION_SIZE + 4;
    case REC_ENGINE: {
      if (n < POSITION_SIZE + 1) {
        return false;
      }
      size_t name = p[POSITION_SIZE];
      return name != 0 && n - (POSITION_SIZE + 1) >= name;
    }
    default:
      return false;
  }
}

/* Whether a stamp matches this build and the replaying engine. */
static GRCORE_Result stamp_matches(const Record * r, const char * engine,
    const void * identity, size_t identity_size, const char ** what) {
  const unsigned char * p = r->payload;
  if (get_u16(p) != GRCORE_VERSION_MAJOR || get_u16(p + 2) != GRCORE_VERSION_MINOR ||
      get_u16(p + 4) != GRCORE_VERSION_PATCH) {
    *what = "the log was written by another version of runtime-core";
    return GRCORE_ERR_UNSUPPORTED;
  }
  size_t at = 6;
  size_t id = p[at++];
  if (id != sizeof GRCORE_BUILD_ID - 1 || memcmp(p + at, GRCORE_BUILD_ID, id) != 0) {
    *what = "the log was written by another build of runtime-core";
    return GRCORE_ERR_UNSUPPORTED;
  }
  at += id;
  size_t name = p[at++];
  if (name != strlen(engine) || memcmp(p + at, engine, name) != 0) {
    *what = "the log was written by another engine";
    return GRCORE_ERR_UNSUPPORTED;
  }
  at += name;
  size_t blob = get_u16(p + at);
  at += 2;
  if (blob != identity_size || (blob != 0 && memcmp(p + at, identity, blob) != 0)) {
    *what = "the log was written with another engine identity";
    return GRCORE_ERR_UNSUPPORTED;
  }
  return GRCORE_OK;
}

/* Checks a whole log. On success `*out_first` is the offset of the record
 * after the stamp and `*out_count` the records after it. */
static GRCORE_Result check_log(const unsigned char * log, size_t size,
    const GRCORE_RecorderLimits * limits, const char * engine,
    const void * identity, size_t identity_size, size_t * out_first,
    uint64_t * out_count, const char ** what) {
  if (size > limits->log_bytes) {
    *what = "the log is larger than its limit";
    return GRCORE_ERR_LIMIT;
  }
  if (size < MAGIC_SIZE || memcmp(log, MAGIC, MAGIC_SIZE) != 0) {
    *what = "the bytes are not a runtime-core log";
    return GRCORE_ERR_FORMAT;
  }
  if (size < MAGIC_SIZE + 5 || size < prefix_size(log)) {
    *what = "a truncated prefix";
    return GRCORE_ERR_CORRUPT;
  }
  if (get_u16(log + MAGIC_SIZE) != KIND_REPLAY_LOG) {
    *what = "another kind of runtime-core container";
    return GRCORE_ERR_UNSUPPORTED;
  }
  uint16_t version = get_u16(log + MAGIC_SIZE + 2);
  if (version == 0) {
    *what = "a format version of zero";
    return GRCORE_ERR_CORRUPT;
  }
  if (version > FORMAT_VERSION) {
    *what = "a newer format version";
    return GRCORE_ERR_UNSUPPORTED;
  }
  size_t at = prefix_size(log);
  uint64_t count = 0;
  size_t first = 0;
  while (at < size) {
    if (size - at < HEADER_SIZE) {
      *what = "a truncated record header";
      return GRCORE_ERR_CORRUPT;
    }
    uint8_t type = log[at];
    uint8_t rversion = log[at + 1];
    uint32_t n = get_u32(log + at + 2);
    /* A length past the bytes there breaks the format whatever it claims;
     * the caps apply to records that are there. */
    if (size - at - HEADER_SIZE < n) {
      *what = "a truncated record";
      return GRCORE_ERR_CORRUPT;
    }
    if (count >= limits->records) {
      *what = "more records than the limit";
      return GRCORE_ERR_LIMIT;
    }
    if (n > limits->record_bytes) {
      *what = "a record larger than the limit";
      return GRCORE_ERR_LIMIT;
    }
    if (rversion == 0) {
      *what = "a record version of zero";
      return GRCORE_ERR_CORRUPT;
    }
    if (rversion > RECORD_VERSION) {
      *what = "a newer record version";
      return GRCORE_ERR_UNSUPPORTED;
    }
    const unsigned char * payload = log + at + HEADER_SIZE;
    if (!payload_valid(type, payload, n)) {
      *what = type < REC_STAMP || type > REC_ENGINE ? "an unknown record type"
                                                    : "a malformed record";
      return GRCORE_ERR_CORRUPT;
    }
    if ((count == 0) != (type == REC_STAMP)) {
      *what = count == 0 ? "the log does not begin with its stamp"
                         : "a second stamp";
      return GRCORE_ERR_CORRUPT;
    }
    if (count == 0) {
      first = at + HEADER_SIZE + n;
    }
    at += HEADER_SIZE + n;
    count++;
  }
  if (count == 0) {
    *what = "the log has no stamp";
    return GRCORE_ERR_CORRUPT;
  }
  /* Only a well-formed log is compared: broken bytes are corrupt whoever
   * wrote them, and a log this build cannot use is unsupported. */
  Record stamp = record_at(log, prefix_size(log));
  GRCORE_Result res = stamp_matches(&stamp, engine, identity, identity_size, what);
  if (res != GRCORE_OK) {
    return res;
  }
  *out_first = first;
  *out_count = count - 1;
  return GRCORE_OK;
}

/* Arms the fuel wake for the next record when it is a request. */
static void arm(GRCORE_Context * c) {
  c->replay_armed = false;
  if (c->replay_left == 0) {
    return;
  }
  Record r = record_at(c->replay_log, c->replay_at);
  if (r.type != REC_REQUEST) {
    return;
  }
  c->replay_wake_at = get_u64(r.payload);
  c->replay_armed = true;
  if (c->fuel_used >= c->replay_wake_at) {
    __atomic_fetch_or(&c->request_word, OVERFLOW_SIGNAL, __ATOMIC_RELEASE);
  }
}

static void advance(GRCORE_Context * c) {
  Record r = record_at(c->replay_log, c->replay_at);
  c->replay_at += HEADER_SIZE + r.size;
  c->replay_left--;
  arm(c);
}

GRCORE_Result grcore_context_replay(GRCORE_Context * context, const void * log,
    size_t size, const GRCORE_RecorderLimits * limits, const char * engine,
    const void * identity, size_t identity_size, const char ** out_what) {
  const char * what = "a bad argument or context";
  if (out_what != NULL) {
    *out_what = NULL;
  }
  if (!attachable(context) || log == NULL || engine == NULL ||
      (identity == NULL && identity_size != 0)) {
    if (out_what != NULL) {
      *out_what = what;
    }
    return GRCORE_ERR_INVALID;
  }
  GRCORE_RecorderLimits l = limits_of(limits);
  size_t first = 0;
  uint64_t count = 0;
  GRCORE_Result res = check_log(log, size, &l, engine, identity, identity_size,
      &first, &count, &what);
  if (res != GRCORE_OK) {
    if (out_what != NULL) {
      *out_what = what;
    }
    return res;
  }
  context->replay_log = log;
  context->replay_size = size;
  context->replay_at = first;
  context->replay_left = count;
  context->replay_divergence = NULL;
  __atomic_store_n(&context->recorder_mode, GRCORE_RECORDER_REPLAY, __ATOMIC_RELEASE);
  arm(context);
  return GRCORE_OK;
}

/* ---- Divergence ----------------------------------------------------------- */

static void diverge(GRCORE_Context * c, const char * what) {
  if (c->replay_divergence == NULL) {
    c->replay_divergence = what;
  }
  c->replay_armed = false;
  /* The next poll must be slow, to unwind: a host read that diverged returns
   * to the engine, which may poll next with nothing else pending. */
  __atomic_fetch_or(&c->request_word, OVERFLOW_SIGNAL, __ATOMIC_RELEASE);
}

void grcore_replay_diverge(GRCORE_Context * context, const char * what) {
  diverge(context, what);
}

bool grcore_replay_divergence(const GRCORE_Context * context, const char ** out_what) {
  if (context == NULL || context->replay_divergence == NULL) {
    return false;
  }
  if (out_what != NULL) {
    *out_what = context->replay_divergence;
  }
  return true;
}

GRCORE_Result grcore_replay_finish(GRCORE_Context * context) {
  if (context == NULL || !grcore_context_owned_by_caller(context) ||
      context->recorder_mode != GRCORE_RECORDER_REPLAY ||
      (context->config != GRCORE_CONFIG_PARKED_OUTSIDE &&
          context->config != GRCORE_CONFIG_PAUSED)) {
    return GRCORE_ERR_INVALID;
  }
  if (context->replay_divergence == NULL && context->replay_left != 0) {
    diverge(context, "the run ended with records left in the log");
  }
  return context->replay_divergence == NULL ? GRCORE_OK : GRCORE_ERR_CORRUPT;
}

/* ---- The poll's hooks ----------------------------------------------------- */

#define MAX_OVERFLOW_WORDS 64

bool grcore_replay_poll(GRCORE_Context * c,
    GRCORE_Verdict * out_verdict, GRCORE_Result * out_result) {
  if (c->replay_divergence == NULL) {
    grcore_context_refresh_derived(c);
    grcore_context_settle_overflow_signal(c);
    GRCORE_Position pos = here(c);
    uint64_t word = __atomic_load_n(&c->request_word, __ATOMIC_ACQUIRE);
    uint64_t live = word & POSTABLE;
    uint64_t live_over[MAX_OVERFLOW_WORDS];
    size_t nlive = grcore_context_overflow_live(c, live_over, MAX_OVERFLOW_WORDS);
    bool have = c->replay_left != 0 &&
        record_at(c->replay_log, c->replay_at).type == REC_REQUEST;
    Record r = {0, NULL, 0};
    GRCORE_Position logged;
    memset(&logged, 0, sizeof logged);
    if (have) {
      r = record_at(c->replay_log, c->replay_at);
      logged = get_position(r.payload);
    }
    if (have && pos.fuel_used > logged.fuel_used) {
      diverge(c, "the run passed the position of a logged request");
    } else if (have && same_position(&pos, &logged)) {
      uint64_t bits = get_u64(r.payload + POSITION_SIZE) & POSTABLE;
      uint32_t nwords = get_u32(r.payload + POSITION_SIZE + 8);
      const unsigned char * w = r.payload + POSITION_SIZE + 12;
      /* What is still pending was left by a handler at an earlier poll, and
       * the log has it again; anything else did not come from the log. */
      bool extra = (live & ~bits) != 0 || nlive > nwords || nlive > MAX_OVERFLOW_WORDS;
      for (size_t i = 0; !extra && i < nlive; i++) {
        extra = (live_over[i] & ~get_u64(w + 8 * i)) != 0;
      }
      if (extra) {
        diverge(c, (live & ~bits & TERMINATE_BIT) != 0
                ? "the host terminated the run"
                : "requests were pending that the log does not have");
      } else {
        __atomic_fetch_or(&c->request_word, bits, __ATOMIC_RELEASE);
        uint64_t words[MAX_OVERFLOW_WORDS];
        size_t n = nwords < MAX_OVERFLOW_WORDS ? nwords : MAX_OVERFLOW_WORDS;
        GRCORE_Result raised = GRCORE_OK;
        for (size_t i = 0; i < nwords; i++) {
          uint64_t one = get_u64(w + 8 * i);
          if (i < MAX_OVERFLOW_WORDS) {
            words[i] = one;
          } else if (one != 0) {
            raised = GRCORE_ERR_UNSUPPORTED; /* more kinds than any context defines */
          }
        }
        if (raised == GRCORE_OK) {
          raised = grcore_context_overflow_raise(c, words, n);
        }
        if (raised != GRCORE_OK) {
          diverge(c, "a logged request could not be raised");
        } else {
          advance(c);
          return false;
        }
      }
    } else if (live != 0 || nlive != 0) {
      diverge(c, (live & TERMINATE_BIT) != 0
              ? "the host terminated the run"
              : "requests were pending that the log does not have");
    } else if (word == 0) {
      /* Nothing logged here and nothing pending: the fast path's answer. */
      *out_verdict = GRCORE_VERDICT_CONTINUE;
      *out_result = GRCORE_OK;
      return true;
    } else {
      return false;
    }
  }
  c->unwind_result = GRCORE_ERR_CORRUPT;
  c->unwind_reason = GRCORE_UNWIND_VERDICT;
  c->last_verdict = GRCORE_VERDICT_UNWIND;
  *out_verdict = GRCORE_VERDICT_UNWIND;
  *out_result = GRCORE_ERR_CORRUPT;
  return true;
}

void grcore_record_poll(GRCORE_Context * c) {
  GRCORE_Recorder * rec = c->recorder;
  if (rec == NULL || rec->ended) {
    return;
  }
  uint64_t bits = c->poll_word & POSTABLE;
  size_t nwords = c->poll_overflow_words;
  while (nwords > 0 && c->poll_overflow[nwords - 1] == 0) {
    nwords--;
  }
  if (bits == 0 && nwords == 0) {
    return;
  }
  GRCORE_Position pos = here(c);
  GRCORE_Result res;
  unsigned char * p = begin_record(rec, REC_REQUEST,
      POSITION_SIZE + 8 + 4 + 8 * nwords, &res);
  if (p == NULL) {
    return; /* The recording has ended; grcore_recorder_ended says so. */
  }
  p = put_position(p, &pos);
  p = put_u64(p, bits);
  p = put_u32(p, (uint32_t)nwords);
  for (size_t i = 0; i < nwords; i++) {
    p = put_u64(p, c->poll_overflow[i]);
  }
}

/* ---- Host and engine records ---------------------------------------------- */

static bool recording(const GRCORE_Context * c) {
  return c != NULL && grcore_context_owned_by_caller(c) &&
      c->recorder_mode == GRCORE_RECORDER_RECORD && c->recorder != NULL;
}

static bool replaying_here(const GRCORE_Context * c) {
  return c != NULL && grcore_context_owned_by_caller(c) &&
      c->recorder_mode == GRCORE_RECORDER_REPLAY;
}

GRCORE_Result grcore_record_host_result(GRCORE_Context * context,
    uint32_t tag, const void * bytes, size_t size) {
  if (!recording(context) || (bytes == NULL && size != 0) ||
      size > SIZE_MAX - (POSITION_SIZE + 4)) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Position pos = here(context);
  GRCORE_Result res;
  unsigned char * p = begin_record(context->recorder, REC_HOST,
      POSITION_SIZE + 4 + size, &res);
  if (p == NULL) {
    return res;
  }
  p = put_position(p, &pos);
  p = put_u32(p, tag);
  put_bytes(p, bytes, size);
  return GRCORE_OK;
}

/* The next record, when it is of `type` at this position; a divergence
 * otherwise. */
static GRCORE_Result take(GRCORE_Context * c, uint8_t type, Record * out,
    const char * mismatch) {
  if (c->replay_divergence != NULL) {
    return GRCORE_ERR_CORRUPT;
  }
  if (c->replay_left == 0) {
    diverge(c, "the run read past the end of the log");
    return GRCORE_ERR_CORRUPT;
  }
  Record r = record_at(c->replay_log, c->replay_at);
  GRCORE_Position pos = here(c);
  GRCORE_Position logged = get_position(r.payload);
  if (r.type != type) {
    diverge(c, mismatch);
    return GRCORE_ERR_CORRUPT;
  }
  if (!same_position(&pos, &logged)) {
    diverge(c, "a logged result was read at another position");
    return GRCORE_ERR_CORRUPT;
  }
  *out = r;
  return GRCORE_OK;
}

GRCORE_Result grcore_replay_host_result(GRCORE_Context * context,
    uint32_t tag, const void ** out_bytes, size_t * out_size) {
  if (!replaying_here(context) || out_bytes == NULL || out_size == NULL) {
    return GRCORE_ERR_INVALID;
  }
  Record r;
  GRCORE_Result res = take(context, REC_HOST, &r,
      "the run called the host where the log has something else");
  if (res != GRCORE_OK) {
    return res;
  }
  if (get_u32(r.payload + POSITION_SIZE) != tag) {
    diverge(context, "a host result was read with another tag");
    return GRCORE_ERR_CORRUPT;
  }
  *out_bytes = r.payload + POSITION_SIZE + 4;
  *out_size = r.size - (POSITION_SIZE + 4);
  advance(context);
  return GRCORE_OK;
}

GRCORE_Result grcore_record_engine(GRCORE_Context * context,
    const GRCORE_Key * key, const void * bytes, size_t size) {
  if (!recording(context) || key == NULL || key->name == NULL ||
      (bytes == NULL && size != 0)) {
    return GRCORE_ERR_INVALID;
  }
  size_t name = strlen(key->name);
  if (name == 0 || name > 255 || size > SIZE_MAX - (POSITION_SIZE + 1 + name)) {
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Position pos = here(context);
  GRCORE_Result res;
  unsigned char * p = begin_record(context->recorder, REC_ENGINE,
      POSITION_SIZE + 1 + name + size, &res);
  if (p == NULL) {
    return res;
  }
  p = put_position(p, &pos);
  p = put_u8(p, (uint8_t)name);
  p = put_bytes(p, key->name, name);
  put_bytes(p, bytes, size);
  return GRCORE_OK;
}

GRCORE_Result grcore_replay_engine(GRCORE_Context * context,
    const GRCORE_Key * key, const void ** out_bytes, size_t * out_size) {
  if (!replaying_here(context) || key == NULL || key->name == NULL ||
      out_bytes == NULL || out_size == NULL) {
    return GRCORE_ERR_INVALID;
  }
  Record r;
  GRCORE_Result res = take(context, REC_ENGINE, &r,
      "the run read an engine record where the log has something else");
  if (res != GRCORE_OK) {
    return res;
  }
  size_t name = r.payload[POSITION_SIZE];
  if (name != strlen(key->name) ||
      memcmp(r.payload + POSITION_SIZE + 1, key->name, name) != 0) {
    diverge(context, "an engine record was read under another key");
    return GRCORE_ERR_CORRUPT;
  }
  *out_bytes = r.payload + POSITION_SIZE + 1 + name;
  *out_size = r.size - (POSITION_SIZE + 1 + name);
  advance(context);
  return GRCORE_OK;
}
