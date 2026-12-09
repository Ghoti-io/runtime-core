/**
 * @file
 *
 * The collector cell and the barrier and allocation descriptors (RC-29).
 *
 * A stub code generator below "compiles" a store, a weak read and an
 * allocation from nothing but the layout descriptor and a context's two
 * descriptors: it reaches the state block only through the cell, at the
 * offset the layout states, and picks its sequence by form. A fake heap
 * fills the descriptors in each form, so every form is executed.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <cstring>
#include <thread>

namespace {

/* The fake heap's state block: what compiled code reaches through the cell.
 * Its layout is the heap's own; only the descriptors' offsets name it. */
struct StateBlock {
  uint64_t magic = 0x5157A7E;
  uint64_t cursor = 0;
  uint64_t limit = 0;
  uint64_t stores_called = 0;
  uint64_t words_called = 0;
  uint64_t weak_called = 0;
  uint64_t slow_allocs = 0;
};

/* The fake heap's slow paths, with the signatures the forms state. */
void store_entry(void * sb, void * holder, void ** slot, void * value) {
  (void)holder;
  static_cast<StateBlock *>(sb)->stores_called++;
  *slot = value;
}
void store_word_entry(void * sb, void * holder, uint64_t * slot, uint64_t value) {
  (void)holder;
  static_cast<StateBlock *>(sb)->words_called++;
  std::memcpy(slot, &value, sizeof value);
}
void * weak_read_entry(void * sb, void * holder, void * const * slot) {
  (void)holder;
  static_cast<StateBlock *>(sb)->weak_called++;
  return *slot;
}
uint64_t weak_read_word_entry(void * sb, void * holder, const uint64_t * slot) {
  (void)holder;
  static_cast<StateBlock *>(sb)->weak_called++;
  return *slot;
}
alignas(16) unsigned char g_slow_arena[4096];
size_t g_slow_used = 0;
void * slow_alloc_entry(void * sb, const void * type, size_t bytes) {
  (void)type;
  static_cast<StateBlock *>(sb)->slow_allocs++;
  void * p = g_slow_arena + g_slow_used;
  g_slow_used += (bytes + 15) & ~size_t{15};
  return p;
}

template <typename F>
GRCORE_CollectorEntry entry(F * f) {
  return reinterpret_cast<GRCORE_CollectorEntry>(f);
}

constexpr uint32_t kMode = 7;
constexpr uint64_t kTypeMarker = 0x7700000000000000ull;

GRCORE_BarrierDescriptor barrier(uint32_t store, uint32_t weak, uint32_t version = 1) {
  GRCORE_BarrierDescriptor d{};
  d.size = sizeof d;
  d.format_version = GRCORE_COLLECTOR_FORMAT_VERSION;
  d.mode_id = kMode;
  d.mode_version = version;
  d.store_form = store;
  d.weak_read_form = weak;
  d.elisions = GRCORE_ELIDE_NOT_A_REFERENCE;
  d.entries[GRCORE_BARRIER_ENTRY_STORE] = entry(store_entry);
  d.entries[GRCORE_BARRIER_ENTRY_STORE_WORD] = entry(store_word_entry);
  d.entries[GRCORE_BARRIER_ENTRY_WEAK_READ] = entry(weak_read_entry);
  d.entries[GRCORE_BARRIER_ENTRY_WEAK_READ_WORD] = entry(weak_read_word_entry);
  return d;
}

GRCORE_AllocDescriptor alloc_desc(uint32_t form, uint32_t version = 1) {
  GRCORE_AllocDescriptor d{};
  d.size = sizeof d;
  d.format_version = GRCORE_COLLECTOR_FORMAT_VERSION;
  d.mode_id = kMode;
  d.mode_version = version;
  d.form = form;
  d.cursor_offset = offsetof(StateBlock, cursor);
  d.limit_offset = offsetof(StateBlock, limit);
  d.rounding = 16;
  d.max_fast_bytes = 256;
  d.header_words = 2;
  d.type_word = 0;
  d.size_word = 1;
  d.header_template[0] = kTypeMarker;
  d.header_template[1] = 0;
  d.slow_path = entry(slow_alloc_entry);
  return d;
}

/* --- The stub code generator ------------------------------------------- */

/* What compiled code does first: load the cell through the context register
 * at the offset the layout states. */
unsigned char * load_cell(GRCORE_Context * c) {
  const GRCORE_JitLayout * l = grcore_jit_layout();
  void * cell;
  std::memcpy(&cell, reinterpret_cast<unsigned char *>(c) + l->collector_cell_offset,
      sizeof cell);
  return static_cast<unsigned char *>(cell);
}

uint64_t at(unsigned char * sb, uint64_t offset) {
  uint64_t v;
  std::memcpy(&v, sb + offset, sizeof v);
  return v;
}

/* A reference store, as the code generator emits it for the descriptor's
 * form. `immediate` is what the generator knows statically about the value. */
void emit_store(GRCORE_Context * c, const GRCORE_BarrierDescriptor * d,
    void * holder, void ** slot, void * value, bool immediate) {
  if (immediate && (d->elisions & GRCORE_ELIDE_NOT_A_REFERENCE) != 0) {
    *slot = value;
    return;
  }
  switch (d->store_form) {
  case GRCORE_STORE_FORM_NONE:
    *slot = value;
    return;
  case GRCORE_STORE_FORM_CALL:
  default: // a form it does not know: the call form, always correct
    reinterpret_cast<void (*)(void *, void *, void **, void *)>(
        d->entries[GRCORE_BARRIER_ENTRY_STORE])(load_cell(c), holder, slot, value);
    return;
  }
}

void emit_store_word(GRCORE_Context * c, const GRCORE_BarrierDescriptor * d,
    void * holder, uint64_t * slot, uint64_t value) {
  if (d->store_form == GRCORE_STORE_FORM_NONE) {
    *slot = value;
    return;
  }
  reinterpret_cast<void (*)(void *, void *, uint64_t *, uint64_t)>(
      d->entries[GRCORE_BARRIER_ENTRY_STORE_WORD])(load_cell(c), holder, slot, value);
}

void * emit_weak_read(GRCORE_Context * c, const GRCORE_BarrierDescriptor * d,
    void * holder, void * const * slot) {
  if (d->weak_read_form == GRCORE_WEAK_READ_FORM_NONE) {
    return *slot;
  }
  return reinterpret_cast<void * (*)(void *, void *, void * const *)>(
      d->entries[GRCORE_BARRIER_ENTRY_WEAK_READ])(load_cell(c), holder, slot);
}

void * emit_alloc(GRCORE_Context * c, const GRCORE_AllocDescriptor * d,
    const void * type, size_t bytes) {
  unsigned char * sb = load_cell(c);
  auto slow = reinterpret_cast<void * (*)(void *, const void *, size_t)>(d->slow_path);
  if (d->form != GRCORE_ALLOC_FORM_BUMP) {
    return slow(sb, type, bytes);
  }
  uint64_t rounded = (bytes + d->rounding - 1) & ~uint64_t{d->rounding - 1};
  uint64_t cursor = at(sb, d->cursor_offset);
  uint64_t limit = at(sb, d->limit_offset);
  uint64_t need = d->header_words * 8u + rounded;
  if (rounded > d->max_fast_bytes || limit - cursor < need) {
    return slow(sb, type, bytes);
  }
  uint64_t next = cursor + need;
  std::memcpy(sb + d->cursor_offset, &next, sizeof next);
  for (uint32_t i = 0; i < d->header_words; i++) {
    uint64_t w = d->header_template[i];
    if (i == d->type_word) {
      w += reinterpret_cast<uintptr_t>(type);
    }
    if (i == d->size_word) {
      w += rounded;
    }
    std::memcpy(reinterpret_cast<void *>(cursor + i * 8u), &w, sizeof w);
  }
  return reinterpret_cast<void *>(cursor + d->header_words * 8u);
}

/* A fake heap attached to a context. */
struct FakeHeap {
  StateBlock sb;
  alignas(16) unsigned char arena[1024] = {};
  GRCORE_BarrierDescriptor b;
  GRCORE_AllocDescriptor a;
  FakeHeap(uint32_t store, uint32_t weak, uint32_t form)
      : b(barrier(store, weak)), a(alloc_desc(form)) {
    sb.cursor = reinterpret_cast<uintptr_t>(arena);
    sb.limit = sb.cursor + sizeof arena;
  }
};

GRCORE_Step finish(GRCORE_Context *, void *) {
  return GRCORE_STEP_FINISHED;
}

GRCORE_Step poll_then_finish(GRCORE_Context * c, void *) {
  (void)GRCORE_POLL(c);
  return GRCORE_STEP_FINISHED;
}

} // namespace

TEST(Collector, TheCellIsAPointerWideWordInsideTheContextAfterTheOtherOffsets) {
  const GRCORE_JitLayout * l = grcore_jit_layout();
  EXPECT_EQ(l->collector_cell_bytes, sizeof(void *));
  EXPECT_EQ(l->collector_cell_offset % sizeof(void *), 0u);
  // Added after every offset code already bakes in, so none of them moved.
  EXPECT_GT(l->collector_cell_offset, l->request_word_offset);
  EXPECT_GT(l->collector_cell_offset, l->walk_cell_offset);
  EXPECT_GT(l->collector_cell_offset, l->native_limit_offset);
  RunWorld w;
  EXPECT_EQ(load_cell(w.ctx), nullptr); // a new context has no collector
  EXPECT_EQ(grcore_context_collector_cell(w.ctx), nullptr);
}

TEST(Collector, AttachStoresTheStateBlockWhereTheLayoutSaysAndDetachClearsIt) {
  RunWorld w;
  FakeHeap h(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_BUMP);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &h.a), GRCORE_OK);
  EXPECT_EQ(load_cell(w.ctx), reinterpret_cast<unsigned char *>(&h.sb));
  EXPECT_EQ(grcore_context_collector_cell(w.ctx), &h.sb);
  EXPECT_EQ(grcore_context_barrier_descriptor(w.ctx), &h.b);
  EXPECT_EQ(grcore_context_alloc_descriptor(w.ctx), &h.a);
  GRCORE_CollectorStamp s = grcore_context_collector_stamp(w.ctx);
  EXPECT_EQ(s.format_version, GRCORE_COLLECTOR_FORMAT_VERSION);
  EXPECT_EQ(s.mode_id, kMode);
  EXPECT_EQ(s.mode_version, 1u);
  // One collector at a time.
  FakeHeap other(GRCORE_STORE_FORM_NONE, GRCORE_WEAK_READ_FORM_NONE, GRCORE_ALLOC_FORM_CALL);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &other.sb, &other.b, &other.a),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_collector_cell(w.ctx), &h.sb);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr), GRCORE_OK);
  EXPECT_EQ(load_cell(w.ctx), nullptr);
  EXPECT_EQ(grcore_context_barrier_descriptor(w.ctx), nullptr);
  EXPECT_EQ(grcore_context_alloc_descriptor(w.ctx), nullptr);
  EXPECT_EQ(grcore_context_collector_stamp(w.ctx).mode_id, GRCORE_COLLECTOR_MODE_NONE);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr),
      GRCORE_ERR_INVALID); // nothing to detach
}

TEST(Collector, AttachRefusesBadArgumentsAndChangesNothing) {
  RunWorld w;
  FakeHeap h(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_BUMP);
  EXPECT_EQ(grcore_context_set_collector(nullptr, &h.sb, &h.b, &h.a), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, nullptr, &h.b, &h.a), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &h.sb, nullptr, &h.a), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, nullptr), GRCORE_ERR_INVALID);
  GRCORE_AllocDescriptor later = alloc_desc(GRCORE_ALLOC_FORM_BUMP, 2);
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &later), GRCORE_ERR_INVALID);
  GRCORE_BarrierDescriptor bad = h.b;
  bad.store_form = GRCORE_STORE_FORM_COUNT;
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &bad, &h.a), GRCORE_ERR_INVALID);
  GRCORE_AllocDescriptor bad_a = h.a;
  bad_a.rounding = 12;
  EXPECT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &bad_a), GRCORE_ERR_INVALID);
  // A non-owner.
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] { other = grcore_context_set_collector(w.ctx, &h.sb, &h.b, &h.a); }).join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_collector_cell(w.ctx), nullptr);
  EXPECT_EQ(grcore_context_barrier_descriptor(w.ctx), nullptr);
  EXPECT_EQ(grcore_context_collector_cell(nullptr), nullptr);
  EXPECT_EQ(grcore_context_barrier_descriptor(nullptr), nullptr);
  EXPECT_EQ(grcore_context_alloc_descriptor(nullptr), nullptr);
  EXPECT_EQ(grcore_context_collector_stamp(nullptr).mode_id, GRCORE_COLLECTOR_MODE_NONE);
}

TEST(Collector, TheBarrierCheckNamesEachFault) {
  const char * why = nullptr;
  GRCORE_BarrierDescriptor good = barrier(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL);
  EXPECT_EQ(grcore_barrier_descriptor_check(&good, &why), GRCORE_OK);
  EXPECT_EQ(grcore_barrier_descriptor_check(nullptr, &why), GRCORE_ERR_INVALID);
  struct Case {
    void (*spoil)(GRCORE_BarrierDescriptor &);
    const char * says;
  } cases[] = {
      {[](GRCORE_BarrierDescriptor & d) { d.size -= 1; }, "size"},
      {[](GRCORE_BarrierDescriptor & d) { d.format_version++; }, "format version"},
      {[](GRCORE_BarrierDescriptor & d) { d.mode_id = GRCORE_COLLECTOR_MODE_NONE; }, "no collector mode"},
      {[](GRCORE_BarrierDescriptor & d) { d.store_form = GRCORE_STORE_FORM_COUNT; }, "store form"},
      {[](GRCORE_BarrierDescriptor & d) { d.weak_read_form = GRCORE_WEAK_READ_FORM_COUNT; }, "weak-read form"},
      {[](GRCORE_BarrierDescriptor & d) { d.elisions = GRCORE_ELIDE_ALL + 1u; }, "elision"},
      {[](GRCORE_BarrierDescriptor & d) { d.entries[GRCORE_BARRIER_ENTRY_STORE] = nullptr; }, "store entry"},
      {[](GRCORE_BarrierDescriptor & d) { d.entries[GRCORE_BARRIER_ENTRY_STORE_WORD] = nullptr; }, "store entry"},
      {[](GRCORE_BarrierDescriptor & d) { d.entries[GRCORE_BARRIER_ENTRY_WEAK_READ] = nullptr; }, "weak-read entry"},
      {[](GRCORE_BarrierDescriptor & d) { d.entries[GRCORE_BARRIER_ENTRY_WEAK_READ_WORD] = nullptr; }, "weak-read entry"},
  };
  for (const Case & c : cases) {
    GRCORE_BarrierDescriptor d = good;
    c.spoil(d);
    why = nullptr;
    EXPECT_EQ(grcore_barrier_descriptor_check(&d, &why), GRCORE_ERR_INVALID) << c.says;
    ASSERT_NE(why, nullptr) << c.says;
    EXPECT_NE(std::strstr(why, c.says), nullptr) << why;
  }
  // The plain forms call nothing, so they need no entries.
  GRCORE_BarrierDescriptor plain = barrier(GRCORE_STORE_FORM_NONE, GRCORE_WEAK_READ_FORM_NONE);
  for (auto & e : plain.entries) {
    e = nullptr;
  }
  EXPECT_EQ(grcore_barrier_descriptor_check(&plain, nullptr), GRCORE_OK);
}

TEST(Collector, TheAllocationCheckNamesEachFault) {
  const char * why = nullptr;
  GRCORE_AllocDescriptor good = alloc_desc(GRCORE_ALLOC_FORM_BUMP);
  EXPECT_EQ(grcore_alloc_descriptor_check(&good, &why), GRCORE_OK);
  EXPECT_EQ(grcore_alloc_descriptor_check(nullptr, &why), GRCORE_ERR_INVALID);
  struct Case {
    void (*spoil)(GRCORE_AllocDescriptor &);
    const char * says;
  } cases[] = {
      {[](GRCORE_AllocDescriptor & d) { d.size += 1; }, "size"},
      {[](GRCORE_AllocDescriptor & d) { d.format_version = 0; }, "format version"},
      {[](GRCORE_AllocDescriptor & d) { d.mode_id = GRCORE_COLLECTOR_MODE_NONE; }, "no collector mode"},
      {[](GRCORE_AllocDescriptor & d) { d.form = GRCORE_ALLOC_FORM_COUNT; }, "allocation form"},
      {[](GRCORE_AllocDescriptor & d) { d.slow_path = nullptr; }, "slow path"},
      {[](GRCORE_AllocDescriptor & d) { d.rounding = 4; }, "power of two"},
      // 240 is a multiple of 24, so only the power-of-two test refuses it.
      {[](GRCORE_AllocDescriptor & d) { d.rounding = 24; d.max_fast_bytes = 240; }, "power of two"},
      {[](GRCORE_AllocDescriptor & d) { d.max_fast_bytes = 100; }, "multiple of the rounding"},
      {[](GRCORE_AllocDescriptor & d) { d.cursor_offset = 4; }, "cursor and the limit"},
      {[](GRCORE_AllocDescriptor & d) { d.limit_offset = d.cursor_offset; }, "cursor and the limit"},
      {[](GRCORE_AllocDescriptor & d) { d.header_words = GRCORE_ALLOC_HEADER_WORDS + 1; }, "header words"},
  };
  for (const Case & c : cases) {
    GRCORE_AllocDescriptor d = good;
    c.spoil(d);
    why = nullptr;
    EXPECT_EQ(grcore_alloc_descriptor_check(&d, &why), GRCORE_ERR_INVALID) << c.says;
    ASSERT_NE(why, nullptr) << c.says;
    EXPECT_NE(std::strstr(why, c.says), nullptr) << why;
  }
  // The call form reads none of the bump fields.
  GRCORE_AllocDescriptor call = alloc_desc(GRCORE_ALLOC_FORM_CALL);
  call.rounding = 0;
  call.cursor_offset = call.limit_offset = 3;
  EXPECT_EQ(grcore_alloc_descriptor_check(&call, nullptr), GRCORE_OK);
}

TEST(Collector, AStubCodeGeneratorStoresThroughEachBarrierForm) {
  void * a = &a;
  void * b = &b;
  for (uint32_t form : {GRCORE_STORE_FORM_NONE, GRCORE_STORE_FORM_CALL}) {
    RunWorld w;
    FakeHeap h(form, form == GRCORE_STORE_FORM_CALL ? GRCORE_WEAK_READ_FORM_CALL
                                                     : GRCORE_WEAK_READ_FORM_NONE,
        GRCORE_ALLOC_FORM_CALL);
    ASSERT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &h.a), GRCORE_OK);
    const GRCORE_BarrierDescriptor * d = grcore_context_barrier_descriptor(w.ctx);
    void * object[2] = {nullptr, nullptr};
    uint64_t words[1] = {0};
    emit_store(w.ctx, d, object, &object[0], a, false);
    emit_store(w.ctx, d, object, &object[1], b, true); // elided: an immediate
    emit_store_word(w.ctx, d, object, &words[0], 0x1234);
    EXPECT_EQ(object[0], a);
    EXPECT_EQ(object[1], b);
    EXPECT_EQ(words[0], 0x1234u);
    EXPECT_EQ(emit_weak_read(w.ctx, d, object, &object[0]), a);
    bool calls = form == GRCORE_STORE_FORM_CALL;
    EXPECT_EQ(h.sb.stores_called, calls ? 1u : 0u);
    EXPECT_EQ(h.sb.words_called, calls ? 1u : 0u);
    EXPECT_EQ(h.sb.weak_called, calls ? 1u : 0u);
    ASSERT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr), GRCORE_OK);
  }
}

TEST(Collector, AStubCodeGeneratorAllocatesThroughEachAllocationForm) {
  RunWorld w;
  FakeHeap h(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_BUMP);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &h.a), GRCORE_OK);
  const GRCORE_AllocDescriptor * d = grcore_context_alloc_descriptor(w.ctx);
  static const int type = 0;
  uint64_t start = h.sb.cursor;
  auto * p = static_cast<unsigned char *>(emit_alloc(w.ctx, d, &type, 20));
  ASSERT_EQ(reinterpret_cast<uintptr_t>(p), start + 16); // two header words
  EXPECT_EQ(h.sb.cursor, start + 16 + 32);              // 20 rounded to 32
  uint64_t header[2];
  std::memcpy(header, p - 16, sizeof header);
  EXPECT_EQ(header[0], kTypeMarker + reinterpret_cast<uintptr_t>(&type));
  EXPECT_EQ(header[1], 32u);
  for (int i = 0; i < 32; i++) {
    EXPECT_EQ(p[i], 0) << i; // the memory past the cursor is zero
  }
  EXPECT_EQ(h.sb.slow_allocs, 0u);
  // Bigger than the fast path serves: the slow path.
  (void)emit_alloc(w.ctx, d, &type, 257);
  EXPECT_EQ(h.sb.slow_allocs, 1u);
  // The heap forces the slow path by making the limit the cursor: no test on
  // the fast path, and the next allocation calls.
  h.sb.limit = h.sb.cursor;
  uint64_t before = h.sb.cursor;
  (void)emit_alloc(w.ctx, d, &type, 8);
  EXPECT_EQ(h.sb.slow_allocs, 2u);
  EXPECT_EQ(h.sb.cursor, before);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr), GRCORE_OK);
  // The call form: every allocation calls.
  FakeHeap c(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_CALL);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, &c.sb, &c.b, &c.a), GRCORE_OK);
  uint64_t cursor = c.sb.cursor;
  (void)emit_alloc(w.ctx, grcore_context_alloc_descriptor(w.ctx), &type, 8);
  EXPECT_EQ(c.sb.slow_allocs, 1u);
  EXPECT_EQ(c.sb.cursor, cursor);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr), GRCORE_OK);
}

TEST(Collector, CodeBindsOnlyToAHeapOfItsModeAndVersion) {
  RunWorld w;
  FakeHeap h(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_BUMP);
  const char * why = nullptr;
  GRCORE_CollectorStamp none = grcore_context_collector_stamp(w.ctx);
  GRCORE_CollectorStamp needs = {GRCORE_COLLECTOR_FORMAT_VERSION, kMode, 1};
  // No collector attached: code that used no descriptor binds, code that did
  // does not.
  EXPECT_EQ(grcore_collector_bind(w.ctx, &none, &why), GRCORE_OK);
  EXPECT_EQ(grcore_collector_bind(w.ctx, &needs, &why), GRCORE_ERR_UNSUPPORTED);
  ASSERT_NE(why, nullptr);
  EXPECT_NE(std::strstr(why, "none attached"), nullptr) << why;
  ASSERT_EQ(grcore_context_set_collector(w.ctx, &h.sb, &h.b, &h.a), GRCORE_OK);
  // Compiled against this heap: binds.
  GRCORE_CollectorStamp compiled = grcore_context_collector_stamp(w.ctx);
  EXPECT_EQ(grcore_collector_bind(w.ctx, &compiled, &why), GRCORE_OK);
  EXPECT_EQ(grcore_collector_bind(w.ctx, &none, &why), GRCORE_OK);
  // Another mode, another version of this mode, another format: refused.
  GRCORE_CollectorStamp s = compiled;
  s.mode_id = kMode + 1;
  why = nullptr;
  ASSERT_EQ(grcore_collector_bind(w.ctx, &s, &why), GRCORE_ERR_UNSUPPORTED);
  ASSERT_NE(why, nullptr);
  EXPECT_NE(std::strstr(why, "another collector mode"), nullptr) << why;
  s = compiled;
  s.mode_version = 2;
  why = nullptr;
  ASSERT_EQ(grcore_collector_bind(w.ctx, &s, &why), GRCORE_ERR_UNSUPPORTED);
  ASSERT_NE(why, nullptr);
  EXPECT_NE(std::strstr(why, "another version"), nullptr) << why;
  s = compiled;
  s.format_version = GRCORE_COLLECTOR_FORMAT_VERSION + 1;
  why = nullptr;
  ASSERT_EQ(grcore_collector_bind(w.ctx, &s, &why), GRCORE_ERR_UNSUPPORTED);
  ASSERT_NE(why, nullptr);
  EXPECT_NE(std::strstr(why, "format version"), nullptr) << why;
  s = none;
  s.format_version = GRCORE_COLLECTOR_FORMAT_VERSION + 1;
  EXPECT_EQ(grcore_collector_bind(w.ctx, &s, &why), GRCORE_ERR_UNSUPPORTED);
  // A second context of the group whose heap is the same mode at another
  // version (torture on, say) does not take this code.
  GRCORE_Context * c2;
  ASSERT_EQ(grcore_context_create(w.group, nullptr, &c2), GRCORE_OK);
  GRCORE_BarrierDescriptor b2 = barrier(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, 2);
  GRCORE_AllocDescriptor a2 = alloc_desc(GRCORE_ALLOC_FORM_CALL, 2);
  StateBlock sb2;
  ASSERT_EQ(grcore_context_set_collector(c2, &sb2, &b2, &a2), GRCORE_OK);
  EXPECT_EQ(grcore_collector_bind(c2, &compiled, &why), GRCORE_ERR_UNSUPPORTED);
  EXPECT_EQ(grcore_context_destroy(c2), GRCORE_OK);
  EXPECT_EQ(grcore_collector_bind(nullptr, &compiled, &why), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_collector_bind(w.ctx, nullptr, &why), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_set_collector(w.ctx, nullptr, nullptr, nullptr), GRCORE_OK);
}

// The core stores the cell and never reads through it: with the cell naming
// an address that faults on any access, everything a context does, and its
// destruction with the collector still attached, runs.
TEST(Collector, TheCoreNeverReadsThroughTheCell) {
  RunWorld w;
  FakeHeap h(GRCORE_STORE_FORM_CALL, GRCORE_WEAK_READ_FORM_CALL, GRCORE_ALLOC_FORM_BUMP);
  void * poison = reinterpret_cast<void *>(uintptr_t{16}); // never mapped
  ASSERT_EQ(grcore_context_set_collector(w.ctx, poison, &h.b, &h.a), GRCORE_OK);
  GRCORE_Outcome outcome = GRCORE_OUTCOME_PAUSED;
  EXPECT_EQ(grcore_run(w.ctx, poll_then_finish, nullptr, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(grcore_run(w.ctx, finish, nullptr, &outcome), GRCORE_OK);
  EXPECT_EQ(grcore_context_collector_cell(w.ctx), poison);
  GRCORE_CollectorStamp s = grcore_context_collector_stamp(w.ctx);
  EXPECT_EQ(grcore_collector_bind(w.ctx, &s, nullptr), GRCORE_OK);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap), GRCORE_OK);
  grcore_snapshot_release(snap);
  // Destroyed with the collector attached (RunWorld's destructor).
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
