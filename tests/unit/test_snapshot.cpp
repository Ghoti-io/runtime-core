/**
 * @file
 *
 * Context snapshots (b/snapshot.h): the object, the walk over the keys that
 * make one, the restore, and every refusal.
 *
 * The keys under test are toys, so that what each hook was asked to do is
 * recorded and an assertion can say it: a snapshot is only as good as the
 * order and the atomicity of the calls the keys see.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

/* What a toy key holds, and what was done to it. */
struct Toy {
  std::string name;
  std::vector<uint64_t> values;
  std::string tag;
  void * scratch = nullptr;           // allocated by APPLY, through the context
  size_t scratch_bytes = 16;
  GRCORE_Context * context = nullptr;
  int check = 0, apply = 0, prepare = 0, commit = 0, abandon = 0;
  GRCORE_Result fail_snapshot = GRCORE_OK;
  GRCORE_Result fail_check = GRCORE_OK;
  GRCORE_Result fail_apply = GRCORE_OK;
  GRCORE_Result fail_prepare = GRCORE_OK;
  const void * seen_env = nullptr;
  std::vector<std::string> * log = nullptr;
};

void note(Toy * t, const char * what) {
  if (t->log != nullptr) {
    t->log->push_back(std::string(what) + ":" + t->name);
  }
}

GRCORE_Result toy_snapshot(
    GRCORE_Context *, void * value, GRCORE_SnapshotWriter * w) {
  auto * t = static_cast<Toy *>(value);
  note(t, "snapshot");
  if (t->fail_snapshot != GRCORE_OK) {
    return t->fail_snapshot;
  }
  GRCORE_Result r = grcore_snapshot_writer_u64(w, t->values.size());
  for (size_t i = 0; r == GRCORE_OK && i < t->values.size(); i++) {
    r = grcore_snapshot_writer_u64(w, t->values[i]);
  }
  if (r == GRCORE_OK) {
    r = grcore_snapshot_writer_string(w, t->tag.c_str());
  }
  return r;
}

void toy_release_scratch(Toy * t) {
  if (t->scratch != nullptr) {
    const GRCORE_Allocator * a = grcore_context_allocator(t->context);
    a->free_fn(a->ctx, t->scratch);
    t->scratch = nullptr;
  }
}

GRCORE_Result toy_restore(GRCORE_Context * c, void * value,
    GRCORE_SnapshotReader * r, void * env, GRCORE_RestoreMode mode) {
  auto * t = static_cast<Toy *>(value);
  t->seen_env = env;
  uint64_t n = 0;
  GRCORE_Result res = grcore_snapshot_reader_u64(r, &n);
  std::vector<uint64_t> values;
  for (uint64_t i = 0; res == GRCORE_OK && i < n; i++) {
    uint64_t v = 0;
    res = grcore_snapshot_reader_u64(r, &v);
    values.push_back(v);
  }
  const char * tag = nullptr;
  if (res == GRCORE_OK) {
    res = grcore_snapshot_reader_string(r, &tag, nullptr);
  }
  if (res != GRCORE_OK) {
    return res;
  }
  if (mode == GRCORE_RESTORE_CHECK) {
    t->check++;
    note(t, "check");
    return t->fail_check;
  }
  note(t, "apply");
  t->apply++;
  if (t->fail_apply != GRCORE_OK) {
    return t->fail_apply;
  }
  const GRCORE_Allocator * a = grcore_context_allocator(c);
  void * scratch = a->malloc_fn(a->ctx, t->scratch_bytes);
  if (scratch == nullptr) {
    return grcore_context_memory_refusals(c) > 0 ? GRCORE_ERR_LIMIT
                                                 : GRCORE_ERR_OOM;
  }
  t->scratch = scratch;
  t->values = values;
  t->tag = tag;
  return GRCORE_OK;
}

GRCORE_Result toy_settle(
    GRCORE_Context *, void * value, void * env, GRCORE_SettleMode mode) {
  auto * t = static_cast<Toy *>(value);
  t->seen_env = env;
  switch (mode) {
    case GRCORE_SETTLE_PREPARE:
      t->prepare++;
      note(t, "prepare");
      return t->fail_prepare;
    case GRCORE_SETTLE_COMMIT:
      t->commit++;
      note(t, "commit");
      return GRCORE_OK;
    case GRCORE_SETTLE_ABANDON:
      t->abandon++;
      note(t, "abandon");
      toy_release_scratch(t);
      t->values.clear();
      t->tag.clear();
      return GRCORE_OK;
  }
  return GRCORE_OK;
}

void toy_destroy(GRCORE_Context *, void * value) {
  toy_release_scratch(static_cast<Toy *>(value));
}

#define TOY_KEY(var, nm)                                                    \
  const GRCORE_Key var = GRCORE_KEY_INIT(nm, GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,    \
      toy_destroy, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1")
TOY_KEY(kToyA, "toy-a");
TOY_KEY(kToyB, "toy-b");
TOY_KEY(kToyTwinOfA, "toy-a");

/* A key that holds a value and takes no part in snapshots. */
const GRCORE_Key kPlain = GRCORE_KEY_INIT("plain", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

/* A world with two toys registered, in the order a test gives. */
struct ToyWorld {
  /* The toys come first so that they are destroyed last: the context's
   * teardown runs their key's destructor. */
  Toy a, b;
  RunWorld w;
  explicit ToyWorld(bool a_first = true, const GRCORE_Allocator * alloc = nullptr)
      : w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, GRCORE_DEFAULT_MEMORY_RESERVE,
            GRCORE_UNLIMITED, GRCORE_UNLIMITED, alloc) {
    a.name = "a";
    b.name = "b";
    a.context = b.context = w.ctx;
    if (a_first) {
      EXPECT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
      EXPECT_EQ(grcore_context_register(w.ctx, &kToyB, &b), GRCORE_OK);
    } else {
      EXPECT_EQ(grcore_context_register(w.ctx, &kToyB, &b), GRCORE_OK);
      EXPECT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
    }
  }
  void fill() {
    a.values = {1, 2, 3};
    a.tag = "alpha";
    b.values = {42};
    b.tag = "";
  }
};

struct Taken {
  GRCORE_Snapshot * s = nullptr;
  ~Taken() { grcore_snapshot_release(s); }
};

} // namespace

TEST(Snapshot, EveryHookedKeyWritesOneBlobInRegistrationOrder) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  ASSERT_EQ(grcore_snapshot_blob_count(t.s), 2u);
  EXPECT_STREQ(grcore_snapshot_blob_name(t.s, 0), "toy-a");
  EXPECT_STREQ(grcore_snapshot_blob_name(t.s, 1), "toy-b");
  EXPECT_EQ(grcore_snapshot_blob_name(t.s, 2), nullptr);
  EXPECT_FALSE(grcore_snapshot_was_paused(t.s));
  EXPECT_EQ(grcore_snapshot_refcount(t.s), 1u);
  const void * data = nullptr;
  size_t size = 0;
  ASSERT_EQ(grcore_snapshot_blob(t.s, "toy-b", &data, &size), GRCORE_OK);
  EXPECT_EQ(size, 8u + 8u + 8u + 1u); // count, one value, string length, NUL
  EXPECT_EQ(grcore_snapshot_blob(t.s, "toy-c", &data, &size), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_snapshot_size(t.s),
      (8u + 3 * 8u + 8u + 6u) + (8u + 8u + 8u + 1u));
}

TEST(Snapshot, AKeyWithNoHooksIsNotPartOfTheSnapshotAndTheHostRegistersItAgain) {
  ToyWorld src;
  int plain = 5;
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kPlain, &plain), GRCORE_OK);
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_EQ(grcore_snapshot_blob_count(t.s), 2u);
  // The destination has no plain key and needs none: it is not a blob.
  ToyWorld dst;
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK);
  EXPECT_EQ(dst.a.values, (std::vector<uint64_t>{1, 2, 3}));
}

TEST(Snapshot, RestoreRebuildsEachKeyAndRunsTheCallsInTheDocumentedOrder) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  // The destination registers in the other order: APPLY follows the
  // snapshot's, SETTLE the destination's.
  std::vector<std::string> log;
  ToyWorld dst(false);
  dst.a.log = dst.b.log = &log;
  ASSERT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK);
  EXPECT_EQ(log, (std::vector<std::string>{"check:a", "check:b", "apply:a",
                     "apply:b", "prepare:b", "prepare:a", "commit:b",
                     "commit:a"}));
  EXPECT_EQ(dst.a.values, (std::vector<uint64_t>{1, 2, 3}));
  EXPECT_EQ(dst.a.tag, "alpha");
  EXPECT_EQ(dst.b.values, (std::vector<uint64_t>{42}));
  EXPECT_EQ(dst.a.abandon + dst.b.abandon, 0);
}

TEST(Snapshot, ASnapshotMayBeRestoredTwiceAndOutlivesTheContextItCameFrom) {
  Taken t;
  {
    ToyWorld src;
    src.fill();
    ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  }
  ToyWorld one, two;
  EXPECT_EQ(grcore_context_restore(one.w.ctx, t.s, nullptr), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(two.w.ctx, t.s, nullptr), GRCORE_OK);
  EXPECT_EQ(one.a.values, two.a.values);
  EXPECT_EQ(one.b.values, two.b.values);
  // Releasing early does not touch what was restored.
  grcore_snapshot_release(t.s);
  t.s = nullptr;
  EXPECT_EQ(one.a.tag, "alpha");
}

TEST(Snapshot, RetainAndReleaseBalanceAndNullIsANoOp) {
  ToyWorld src;
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_EQ(grcore_snapshot_retain(t.s), t.s);
  EXPECT_EQ(grcore_snapshot_refcount(t.s), 2u);
  grcore_snapshot_release(t.s);
  EXPECT_EQ(grcore_snapshot_refcount(t.s), 1u);
  EXPECT_EQ(grcore_snapshot_retain(nullptr), nullptr);
  grcore_snapshot_release(nullptr);
  EXPECT_EQ(grcore_snapshot_refcount(nullptr), 0u);
  EXPECT_EQ(grcore_snapshot_size(nullptr), 0u);
  EXPECT_EQ(grcore_snapshot_blob_count(nullptr), 0u);
  EXPECT_EQ(grcore_snapshot_blob_name(nullptr, 0), nullptr);
  EXPECT_FALSE(grcore_snapshot_was_paused(nullptr));
}

TEST(Snapshot, TheEnvironmentLookupIsAskedByKeyNameAndItsAnswerReachesBothHooks) {
  ToyWorld src;
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  ToyWorld dst;
  static int env_a = 1, env_b = 2;
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.lookup = [](void *, const char * name) -> void * {
    return std::strcmp(name, "toy-a") == 0 ? &env_a
        : std::strcmp(name, "toy-b") == 0  ? &env_b
                                           : nullptr;
  };
  ASSERT_EQ(grcore_context_restore(dst.w.ctx, t.s, &env), GRCORE_OK);
  EXPECT_EQ(dst.a.seen_env, &env_a);
  EXPECT_EQ(dst.b.seen_env, &env_b);
}

/* ---- Refusing to take ---------------------------------------------------- */

TEST(Snapshot, TakeIsRefusedWhileRunningAndAtPollAndChangesNothing) {
  Toy a;
  Probe probe("p");
  RunWorld w;
  a.name = "a";
  a.context = w.ctx;
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
  GRCORE_Result while_running = GRCORE_OK, at_poll = GRCORE_OK;
  GRCORE_Snapshot * sentinel = reinterpret_cast<GRCORE_Snapshot *>(0x1234);
  GRCORE_Snapshot * out_running = sentinel;
  GRCORE_Snapshot * out_poll = sentinel;
  probe.extra = [&](GRCORE_Context * c, GRCORE_PollCall *) {
    at_poll = grcore_context_snapshot(c, nullptr, &out_poll);
  };
  ASSERT_EQ(grcore_context_register(w.ctx, &kObserveKey, &probe), GRCORE_OK);
  Fn fn;
  fn.body = [&](GRCORE_Context * c) {
    while_running = grcore_context_snapshot(c, nullptr, &out_running);
    grcore_context_charge_fuel(c, 1);
    GRCORE_Verdict v = grcore_poll(c, GRCORE_Location{__FILE__, __LINE__});
    return v == GRCORE_VERDICT_PAUSE ? GRCORE_STEP_PAUSED : GRCORE_STEP_FINISHED;
  };
  GRCORE_Outcome outcome;
  // The observe handler only runs on a slow poll: make one pending.
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, 0), GRCORE_OK);
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  EXPECT_EQ(while_running, GRCORE_ERR_INVALID);
  EXPECT_EQ(out_running, sentinel);
  EXPECT_EQ(at_poll, GRCORE_ERR_INVALID);
  EXPECT_EQ(out_poll, sentinel);
  EXPECT_EQ(a.apply + a.check, 0);
}

TEST(Snapshot, TakeIsRefusedWithAFuelScopeOpenAndWorksAfterItCloses) {
  ToyWorld w;
  uint64_t id = 0;
  ASSERT_EQ(grcore_context_fuel_scope_open(
                w.w.ctx, 100, GRCORE_SCOPE_POLICY_UNWIND, &id),
      GRCORE_OK);
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, &out), GRCORE_ERR_INVALID);
  EXPECT_EQ(out, nullptr);
  ASSERT_EQ(grcore_context_fuel_scope_close(w.w.ctx, id), GRCORE_OK);
  EXPECT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, &out), GRCORE_OK);
  grcore_snapshot_release(out);
}

TEST(Snapshot, TakeIsRefusedFromAnotherThread) {
  ToyWorld w;
  GRCORE_Result r = GRCORE_OK;
  std::thread([&] {
    GRCORE_Snapshot * out = nullptr;
    r = grcore_context_snapshot(w.w.ctx, nullptr, &out);
  }).join();
  EXPECT_EQ(r, GRCORE_ERR_INVALID);
}

TEST(Snapshot, NullArgumentsAreRefused) {
  ToyWorld w;
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(nullptr, nullptr, &out), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_restore(nullptr, nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_restore(w.w.ctx, nullptr, nullptr), GRCORE_ERR_INVALID);
}

TEST(Snapshot, AKeyThatRefusesRefusesTheWholeSnapshotAndLeavesNothingAllocated) {
  for (GRCORE_Result why : {GRCORE_ERR_INVALID, GRCORE_ERR_OOM, GRCORE_ERR_LIMIT}) {
    TrackingAllocator mem;
    ToyWorld w;
    w.fill();
    w.b.fail_snapshot = why;
    GRCORE_Snapshot * out = nullptr;
    EXPECT_EQ(grcore_context_snapshot(w.w.ctx, mem.get(), &out), why);
    EXPECT_EQ(out, nullptr);
    EXPECT_EQ(mem.live, 0) << "a refused snapshot must free what it made";
  }
}

TEST(Snapshot, IncompleteHooksNullNamesManyCardinalityAndDuplicateNamesAreRefused) {
  static const GRCORE_Key only_snapshot = GRCORE_KEY_INIT("half", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, nullptr, nullptr, "test 1");
  static const GRCORE_Key no_settle = GRCORE_KEY_INIT("nosettle", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, nullptr, "test 1");
  static const GRCORE_Key no_name = GRCORE_KEY_INIT(nullptr, GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1");
  static const GRCORE_Key many = GRCORE_KEY_INIT("many", GRCORE_CARDINALITY_MANY,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1");
  for (const GRCORE_Key * k : {&only_snapshot, &no_settle, &no_name, &many}) {
    Toy t;
    RunWorld w;
    t.context = w.ctx;
    ASSERT_EQ(grcore_context_register(w.ctx, k, &t), GRCORE_OK);
    GRCORE_Snapshot * out = nullptr;
    EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &out), GRCORE_ERR_INVALID)
        << (k->name != nullptr ? k->name : "(no name)");
    EXPECT_EQ(out, nullptr);
  }
  Toy a, twin;
  RunWorld w;
  a.context = twin.context = w.ctx;
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyTwinOfA, &twin), GRCORE_OK);
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &out), GRCORE_ERR_INVALID)
      << "two blobs of one name";
}

/* ---- Refusing to restore, and atomicity ------------------------------------ */

TEST(Snapshot, ABlobWithNoKeyAndAKeyWithNoBlobAreBothRefusedBeforeAnyChange) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  {
    RunWorld w; // no keys at all
    EXPECT_EQ(grcore_context_restore(w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  }
  {
    Toy a;
    RunWorld w; // only one of the two
    a.context = w.ctx;
    ASSERT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
    EXPECT_EQ(grcore_context_restore(w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
    EXPECT_EQ(a.check + a.apply, 0);
  }
  {
    // A destination with an extra hooked key: it would be left fresh in a
    // context that is otherwise not.
    Toy e;
    ToyWorld w;
    static const GRCORE_Key extra = GRCORE_KEY_INIT("toy-extra", GRCORE_CARDINALITY_ONE,
        GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1");
    e.context = w.w.ctx;
    ASSERT_EQ(grcore_context_register(w.w.ctx, &extra, &e), GRCORE_OK);
    EXPECT_EQ(grcore_context_restore(w.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
    EXPECT_EQ(w.a.check + w.a.apply + w.b.check + w.b.apply, 0);
  }
}

TEST(Snapshot, ACheckThatRefusesStopsBeforeAnyKeyIsApplied) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  ToyWorld dst;
  dst.b.fail_check = GRCORE_ERR_INVALID;
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(dst.a.check, 1);
  EXPECT_EQ(dst.a.apply + dst.b.apply, 0) << "CHECK is the pass that changes nothing";
  EXPECT_TRUE(dst.a.values.empty());
}

TEST(Snapshot, AnApplyThatFailsAbandonsTheKeysAppliedBeforeItNewestFirst) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  for (GRCORE_Result why : {GRCORE_ERR_LIMIT, GRCORE_ERR_OOM}) {
    std::vector<std::string> log;
    ToyWorld dst;
    dst.a.log = dst.b.log = &log;
    dst.b.fail_apply = why;
    EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), why);
    EXPECT_EQ(log, (std::vector<std::string>{"check:a", "check:b", "apply:a",
                       "apply:b", "abandon:a"}));
    EXPECT_TRUE(dst.a.values.empty());
    EXPECT_EQ(dst.a.scratch, nullptr);
    EXPECT_EQ(dst.a.commit + dst.b.commit, 0);
    // The destination is still a fresh context: a restore now succeeds.
    dst.b.fail_apply = GRCORE_OK;
    EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK);
    EXPECT_EQ(dst.a.values, (std::vector<uint64_t>{1, 2, 3}));
  }
}

TEST(Snapshot, APrepareThatFailsAbandonsEveryAppliedKeyAndCommitsNone) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<std::string> log;
  ToyWorld dst;
  dst.a.log = dst.b.log = &log;
  dst.b.fail_prepare = GRCORE_ERR_INVALID;
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(log, (std::vector<std::string>{"check:a", "check:b", "apply:a",
                     "apply:b", "prepare:a", "prepare:b", "abandon:b",
                     "abandon:a"}));
  EXPECT_EQ(dst.a.commit + dst.b.commit, 0);
  EXPECT_EQ(dst.a.scratch, nullptr);
  EXPECT_EQ(dst.b.scratch, nullptr);
}

TEST(Snapshot, RestoreIsRefusedIntoAContextThatIsNotParkedOutsideRunOrIsNotOurs) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  ToyWorld dst;
  GRCORE_Result r = GRCORE_OK;
  std::thread([&] { r = grcore_context_restore(dst.w.ctx, t.s, nullptr); }).join();
  EXPECT_EQ(r, GRCORE_ERR_INVALID);
  EXPECT_EQ(dst.a.check, 0);
  // Open scope: not fresh.
  uint64_t id = 0;
  ASSERT_EQ(grcore_context_fuel_scope_open(
                dst.w.ctx, 100, GRCORE_SCOPE_POLICY_UNWIND, &id),
      GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(dst.a.check, 0);
}

/* ---- Paused contexts ------------------------------------------------------ */

namespace {

/* A guest whose position lives in a toy-like key, so a snapshot carries it. */
struct GuestHolder {
  CountingGuest g;
};
GRCORE_Result guest_snapshot(
    GRCORE_Context *, void * value, GRCORE_SnapshotWriter * w) {
  auto * h = static_cast<GuestHolder *>(value);
  GRCORE_Result r = grcore_snapshot_writer_u64(w, h->g.n);
  if (r == GRCORE_OK) r = grcore_snapshot_writer_u64(w, h->g.pos);
  if (r == GRCORE_OK) r = grcore_snapshot_writer_u64(w, h->g.sum);
  return r;
}
GRCORE_Result guest_restore(GRCORE_Context *, void * value,
    GRCORE_SnapshotReader * r, void *, GRCORE_RestoreMode mode) {
  auto * h = static_cast<GuestHolder *>(value);
  uint64_t n, pos, sum;
  GRCORE_Result res = grcore_snapshot_reader_u64(r, &n);
  if (res == GRCORE_OK) res = grcore_snapshot_reader_u64(r, &pos);
  if (res == GRCORE_OK) res = grcore_snapshot_reader_u64(r, &sum);
  if (res == GRCORE_OK && mode == GRCORE_RESTORE_APPLY) {
    h->g.n = n;
    h->g.pos = pos;
    h->g.sum = sum;
  }
  return res;
}
GRCORE_Result guest_settle(
    GRCORE_Context *, void * value, void *, GRCORE_SettleMode mode) {
  if (mode == GRCORE_SETTLE_ABANDON) {
    static_cast<GuestHolder *>(value)->g = CountingGuest();
  }
  return GRCORE_OK;
}
const GRCORE_Key kGuestKey = GRCORE_KEY_INIT("counting-guest", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, guest_snapshot, guest_restore,
    guest_settle, "test 1");

} // namespace

/* The destination has a life of its own behind it: it spent fuel and paused on
 * it. design.md: a restored context's fuel used is the source's (E-M7-2) and
 * it reports no pause keys, so neither may be what that life left. */
TEST(Snapshot, ARestoreIntoAContextThatAlreadyRanReportsNoStaleKeysAndTheSourcesFuel) {
  GuestHolder src_guest;
  src_guest.g.n = 200;
  RunWorld src(50);
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &src_guest), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, counting_entry, &src_guest.g, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);

  GuestHolder dst_guest;
  dst_guest.g.n = 200;
  RunWorld dst(30);
  ASSERT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &dst_guest), GRCORE_OK);
  ASSERT_EQ(grcore_run(dst.ctx, counting_entry, &dst_guest.g, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  // A paused context is not a destination; end its life by terminating it.
  GRCORE_Port * port;
  ASSERT_EQ(grcore_context_port(dst.ctx, &port), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(port, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
  ASSERT_EQ(grcore_resume(dst.ctx, &outcome), GRCORE_ERR_LIMIT);
  grcore_port_release(port);
  ASSERT_GT(grcore_context_fuel_used(dst.ctx), 0u) << "the control: it spent some";
  ASSERT_EQ(grcore_context_pause_key_count(dst.ctx), 1u) << "the control: it has a key";

  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.entry = counting_entry;
  env.entry_state = &dst_guest.g;
  env.pause_file = kCountingPollFile;
  ASSERT_NE(grcore_context_fuel_used(dst.ctx), grcore_snapshot_fuel_used(t.s))
      << "the control: the destination's own life spent a different amount";
  ASSERT_EQ(grcore_context_restore(dst.ctx, t.s, &env), GRCORE_OK);
  EXPECT_EQ(grcore_context_fuel_used(dst.ctx), grcore_snapshot_fuel_used(t.s));
  EXPECT_EQ(grcore_context_pause_key_count(dst.ctx), 0u);
}

TEST(Snapshot, APausedContextRestoresPausedAndResumesToTheUninterruptedAnswer) {
  GuestHolder src_guest;
  src_guest.g.n = 200;
  RunWorld src(50);
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &src_guest), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, counting_entry, &src_guest.g, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  ASSERT_GT(src_guest.g.pos, 0u);
  ASSERT_LT(src_guest.g.pos, 200u);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_TRUE(grcore_snapshot_was_paused(t.s));

  GuestHolder dst_guest;
  RunWorld dst; // its own budgets: unlimited fuel here
  ASSERT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &dst_guest), GRCORE_OK);
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.entry = counting_entry;
  env.entry_state = &dst_guest.g;
  env.pause_file = kCountingPollFile;
  ASSERT_EQ(grcore_context_restore(dst.ctx, t.s, &env), GRCORE_OK);
  EXPECT_EQ(grcore_context_state(dst.ctx), GRCORE_CONTEXT_PAUSED);
  ASSERT_GT(grcore_context_fuel_used(src.ctx), 0u) << "the control: the source spent some";
  EXPECT_EQ(grcore_snapshot_fuel_used(t.s), grcore_context_fuel_used(src.ctx));
  EXPECT_EQ(grcore_context_fuel_used(dst.ctx), grcore_context_fuel_used(src.ctx))
      << "the fuel the source used goes on (E-M7-2)";
  GRCORE_Location where = grcore_context_pause_location(dst.ctx);
  EXPECT_STREQ(where.file, kCountingPollFile);
  EXPECT_EQ(where.line, grcore_context_pause_location(src.ctx).line);
  ASSERT_EQ(grcore_resume(dst.ctx, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(dst_guest.g.sum, sum_below(200));
  // The source is untouched and can finish too, to the same answer.
  ASSERT_EQ(grcore_context_set_fuel(src.ctx, GRCORE_UNLIMITED), GRCORE_OK);
  ASSERT_EQ(grcore_resume(src.ctx, &outcome), GRCORE_OK);
  EXPECT_EQ(src_guest.g.sum, dst_guest.g.sum);
}

TEST(Snapshot, APausedSnapshotNeedsAnEntryToResumeWith) {
  GuestHolder g;
  g.g.n = 100;
  RunWorld src(10);
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &g), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, counting_entry, &g.g, &outcome), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  GuestHolder d;
  RunWorld dst;
  ASSERT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &d), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  GRCORE_RestoreEnv no_entry = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  EXPECT_EQ(grcore_context_restore(dst.ctx, t.s, &no_entry), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_state(dst.ctx), GRCORE_CONTEXT_PARKED);
  EXPECT_EQ(d.g.pos, 0u);
}

TEST(Snapshot, AParkedContextRestoresParkedAndRunsAsAFreshOneWould) {
  GuestHolder src_guest;
  src_guest.g.n = 60;
  RunWorld src;
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &src_guest), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_FALSE(grcore_snapshot_was_paused(t.s));
  GuestHolder dst_guest;
  RunWorld dst;
  ASSERT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &dst_guest), GRCORE_OK);
  ASSERT_EQ(grcore_context_restore(dst.ctx, t.s, nullptr), GRCORE_OK);
  EXPECT_EQ(grcore_context_state(dst.ctx), GRCORE_CONTEXT_PARKED);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(dst.ctx, counting_entry, &dst_guest.g, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(dst_guest.g.sum, sum_below(60));
}

TEST(Snapshot, TheDestinationsBudgetsAreItsOwnNotTheSnapshots) {
  GuestHolder src_guest;
  src_guest.g.n = 100;
  RunWorld src(30);
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &src_guest), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, counting_entry, &src_guest.g, &outcome), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  GuestHolder dst_guest;
  RunWorld dst(5); // a smaller budget than the source had
  ASSERT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &dst_guest), GRCORE_OK);
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.entry = counting_entry;
  env.entry_state = &dst_guest.g;
  ASSERT_EQ(grcore_context_restore(dst.ctx, t.s, &env), GRCORE_OK);
  EXPECT_EQ(grcore_context_fuel_limit(dst.ctx), 5u);
  ASSERT_EQ(grcore_resume(dst.ctx, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_PAUSED) << "the destination's 5 units ran out";
}

/* ---- The writer and the reader --------------------------------------------- */

TEST(Snapshot, AReaderThatRunsPastTheEndFailsAndStaysFailed) {
  struct Reads {
    static GRCORE_Result restore(GRCORE_Context *, void *,
        GRCORE_SnapshotReader * r, void * env, GRCORE_RestoreMode) {
      auto * out = static_cast<std::vector<GRCORE_Result> *>(env);
      uint64_t v;
      out->push_back(grcore_snapshot_reader_u64(r, &v));
      out->push_back(grcore_snapshot_reader_u64(r, &v)); // past the end
      char b;
      out->push_back(grcore_snapshot_reader_read(r, &b, 1));
      out->push_back(static_cast<GRCORE_Result>(grcore_snapshot_reader_remaining(r)));
      return GRCORE_OK;
    }
    static GRCORE_Result snapshot(
        GRCORE_Context *, void *, GRCORE_SnapshotWriter * w) {
      return grcore_snapshot_writer_u64(w, 7);
    }
    static GRCORE_Result settle(
        GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
      return GRCORE_OK;
    }
  };
  static const GRCORE_Key k = GRCORE_KEY_INIT("reads", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, Reads::snapshot, Reads::restore,
      Reads::settle, "test 1");
  int token = 0;
  RunWorld a;
  ASSERT_EQ(grcore_context_register(a.ctx, &k, &token), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(a.ctx, nullptr, &t.s), GRCORE_OK);
  RunWorld b;
  ASSERT_EQ(grcore_context_register(b.ctx, &k, &token), GRCORE_OK);
  std::vector<GRCORE_Result> seen;
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.user = &seen;
  env.lookup = [](void * u, const char *) -> void * { return u; };
  ASSERT_EQ(grcore_context_restore(b.ctx, t.s, &env), GRCORE_OK);
  // CHECK and APPLY each read the same blob from its start.
  ASSERT_EQ(seen.size(), 8u);
  for (size_t i : {0u, 4u}) {
    EXPECT_EQ(seen[i], GRCORE_OK);
    EXPECT_EQ(seen[i + 1], GRCORE_ERR_CORRUPT);
    EXPECT_EQ(seen[i + 2], GRCORE_ERR_CORRUPT) << "a failed reader stays failed";
    EXPECT_EQ(seen[i + 3], static_cast<GRCORE_Result>(0));
  }
}

TEST(Snapshot, AStringMissingItsTerminatorIsCorruptNotARead) {
  struct Bad {
    static GRCORE_Result snapshot(
        GRCORE_Context *, void *, GRCORE_SnapshotWriter * w) {
      // A length of 3 followed by four bytes none of which is NUL.
      GRCORE_Result r = grcore_snapshot_writer_u64(w, 3);
      return r == GRCORE_OK ? grcore_snapshot_writer_write(w, "abcd", 4) : r;
    }
    static GRCORE_Result restore(GRCORE_Context *, void *,
        GRCORE_SnapshotReader * r, void * env, GRCORE_RestoreMode) {
      const char * text;
      *static_cast<GRCORE_Result *>(env) =
          grcore_snapshot_reader_string(r, &text, nullptr);
      return GRCORE_OK;
    }
    static GRCORE_Result settle(
        GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
      return GRCORE_OK;
    }
  };
  static const GRCORE_Key k = GRCORE_KEY_INIT("bad-string", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, Bad::snapshot, Bad::restore,
      Bad::settle, "test 1");
  int token = 0;
  RunWorld a, b;
  ASSERT_EQ(grcore_context_register(a.ctx, &k, &token), GRCORE_OK);
  ASSERT_EQ(grcore_context_register(b.ctx, &k, &token), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(a.ctx, nullptr, &t.s), GRCORE_OK);
  GRCORE_Result seen = GRCORE_OK;
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.user = &seen;
  env.lookup = [](void * u, const char *) -> void * { return u; };
  ASSERT_EQ(grcore_context_restore(b.ctx, t.s, &env), GRCORE_OK);
  EXPECT_EQ(seen, GRCORE_ERR_CORRUPT);
}

TEST(Snapshot, AWriterRefusesNullDataWithBytesAndTheBlobStaysWhole) {
  struct W {
    static GRCORE_Result snapshot(
        GRCORE_Context *, void * value, GRCORE_SnapshotWriter * w) {
      auto * r = static_cast<GRCORE_Result *>(value);
      *r = grcore_snapshot_writer_write(w, nullptr, 3);
      EXPECT_EQ(grcore_snapshot_writer_write(w, nullptr, 0), GRCORE_OK);
      EXPECT_EQ(grcore_snapshot_writer_size(w), 0u);
      EXPECT_NE(grcore_snapshot_writer_allocator(w), nullptr);
      return GRCORE_OK;
    }
    static GRCORE_Result restore(GRCORE_Context *, void *,
        GRCORE_SnapshotReader *, void *, GRCORE_RestoreMode) {
      return GRCORE_OK;
    }
    static GRCORE_Result settle(
        GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
      return GRCORE_OK;
    }
  };
  static const GRCORE_Key k = GRCORE_KEY_INIT("w", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
      nullptr, nullptr, W::snapshot, W::restore, W::settle, "test 1");
  GRCORE_Result seen = GRCORE_OK;
  RunWorld a;
  ASSERT_EQ(grcore_context_register(a.ctx, &k, &seen), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(a.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_EQ(seen, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_snapshot_size(t.s), 0u);
}

TEST(Snapshot, AWriterPastTheCapIsALimitErrorAndTheBlobStaysWhole) {
  struct W {
    static GRCORE_Result snapshot(
        GRCORE_Context *, void * value, GRCORE_SnapshotWriter * w) {
      auto * out = static_cast<GRCORE_Result *>(value);
      char c = 0;
      /* The pointer is never read: the size is refused first. */
      out[0] = grcore_snapshot_writer_write(
          w, &c, (size_t)GRCORE_SNAPSHOT_MAX_BYTES + 1u);
      out[1] = grcore_snapshot_writer_write(w, &c, 1);
      out[2] = grcore_snapshot_writer_write(
          w, &c, (size_t)GRCORE_SNAPSHOT_MAX_BYTES); // total + size past it
      EXPECT_EQ(grcore_snapshot_writer_size(w), 1u);
      return GRCORE_OK;
    }
    static GRCORE_Result restore(GRCORE_Context *, void *,
        GRCORE_SnapshotReader *, void *, GRCORE_RestoreMode) {
      return GRCORE_OK;
    }
    static GRCORE_Result settle(
        GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
      return GRCORE_OK;
    }
  };
  static const GRCORE_Key k = GRCORE_KEY_INIT("cap", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
      nullptr, nullptr, W::snapshot, W::restore, W::settle, "test 1");
  GRCORE_Result seen[3] = {GRCORE_OK, GRCORE_OK, GRCORE_OK};
  RunWorld a;
  ASSERT_EQ(grcore_context_register(a.ctx, &k, seen), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(a.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_EQ(seen[0], GRCORE_ERR_LIMIT);
  EXPECT_EQ(seen[1], GRCORE_OK);
  EXPECT_EQ(seen[2], GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_snapshot_size(t.s), 1u);
}

TEST(Snapshot, ADestinationKeyWithHooksAndNoNameIsRefusedNotDereferenced) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  Toy n;
  ToyWorld w;
  static const GRCORE_Key nameless = GRCORE_KEY_INIT(nullptr, GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1");
  n.context = w.w.ctx;
  ASSERT_EQ(grcore_context_register(w.w.ctx, &nameless, &n), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(w.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(w.a.check + w.a.apply + w.b.check + w.b.apply, 0);
}

/* ---- Allocation failure ------------------------------------------------------ */

TEST(Snapshot, EveryAllocationFailureDuringTakeIsACleanErrorWithNothingLeaked) {
  long total = 0;
  {
    TrackingAllocator probe;
    ToyWorld w;
    w.fill();
    GRCORE_Snapshot * s = nullptr;
    ASSERT_EQ(grcore_context_snapshot(w.w.ctx, probe.get(), &s), GRCORE_OK);
    grcore_snapshot_release(s);
    total = probe.calls;
  }
  ASSERT_GT(total, 3);
  for (long n = 1; n <= total; n++) {
    TrackingAllocator mem;
    mem.fail_at = n;
    ToyWorld w;
    w.fill();
    GRCORE_Snapshot * out = nullptr;
    EXPECT_EQ(grcore_context_snapshot(w.w.ctx, mem.get(), &out), GRCORE_ERR_OOM)
        << "failing allocation " << n;
    EXPECT_EQ(out, nullptr);
    EXPECT_EQ(mem.live, 0) << "leak at allocation " << n;
  }
}

TEST(Snapshot, EveryAllocationFailureDuringRestoreLeavesTheDestinationFreshAndLeaksNothing) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  long total = 0;
  {
    TrackingAllocator probe;
    ToyWorld dst(true, probe.get());
    long before = probe.calls;
    ASSERT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK);
    total = probe.calls - before;
  }
  ASSERT_GE(total, 2);
  for (long k = 1; k <= total; k++) {
    TrackingAllocator mem;
    {
      ToyWorld dst(true, mem.get());
      mem.fail_at = mem.calls + k;
      GRCORE_Result r = grcore_context_restore(dst.w.ctx, t.s, nullptr);
      EXPECT_EQ(r, GRCORE_ERR_OOM) << "failing restore allocation " << k;
      EXPECT_EQ(dst.a.scratch, nullptr);
      EXPECT_EQ(dst.b.scratch, nullptr);
      EXPECT_TRUE(dst.a.values.empty());
      EXPECT_EQ(dst.a.commit, 0);
      mem.fail_at = 0;
      // Still fresh, so a second attempt works.
      EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK);
    }
    EXPECT_EQ(mem.live, 0) << "leak when restore allocation " << k << " failed";
  }
}

TEST(Snapshot, ADestinationOverItsMemoryBudgetFailsWithLimitAndStaysFresh) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  Toy a, b;
  RunWorld w(GRCORE_UNLIMITED, 64, 0); // 64 bytes, no reserve
  a.name = "a";
  b.name = "b";
  a.context = b.context = w.ctx;
  a.scratch_bytes = b.scratch_bytes = 4096;
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyB, &b), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(w.ctx, t.s, nullptr), GRCORE_ERR_LIMIT);
  EXPECT_EQ(a.scratch, nullptr);
  EXPECT_TRUE(a.values.empty());
  EXPECT_EQ(a.abandon, 0) << "the key that failed released its own";
  EXPECT_EQ(grcore_context_state(w.ctx), GRCORE_CONTEXT_PARKED);
}

/* ---- Threads ----------------------------------------------------------------- */

TEST(Snapshot, OneSnapshotRestoredConcurrentlyIntoContextsOnManyThreads) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::atomic<int> good{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; i++) {
    threads.emplace_back([&] {
      for (int round = 0; round < 50; round++) {
        grcore_snapshot_retain(t.s);
        ToyWorld dst;
        if (grcore_context_restore(dst.w.ctx, t.s, nullptr) == GRCORE_OK &&
            dst.a.values == std::vector<uint64_t>{1, 2, 3} &&
            dst.a.tag == "alpha") {
          good++;
        }
        grcore_snapshot_release(t.s);
      }
    });
  }
  for (auto & th : threads) {
    th.join();
  }
  EXPECT_EQ(good.load(), 8 * 50);
  EXPECT_EQ(grcore_snapshot_refcount(t.s), 1u);
}

TEST(Snapshot, ThePausedContextMigratesAfterTheSnapshotAndTheSnapshotIsUnaffected) {
  GuestHolder g;
  g.g.n = 120;
  RunWorld src(40);
  ASSERT_EQ(grcore_context_register(src.ctx, &kGuestKey, &g), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, counting_entry, &g.g, &outcome), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  // Restore on another thread while this one keeps the source.
  uint64_t sum = 0;
  std::thread([&] {
    GuestHolder d;
    RunWorld dst;
    EXPECT_EQ(grcore_context_register(dst.ctx, &kGuestKey, &d), GRCORE_OK);
    GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
    env.entry = counting_entry;
    env.entry_state = &d.g;
    EXPECT_EQ(grcore_context_restore(dst.ctx, t.s, &env), GRCORE_OK);
    GRCORE_Outcome o;
    EXPECT_EQ(grcore_resume(dst.ctx, &o), GRCORE_OK);
    sum = d.g.sum;
  }).join();
  EXPECT_EQ(sum, sum_below(120));
}

/* ---- Robustness: a nameless key, and the writer's cap ------------------------ */

TEST(Snapshot, ANamelessHookedDestinationKeyIsRefusedNotDereferenced) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  static const GRCORE_Key nameless = GRCORE_KEY_INIT(nullptr, GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, toy_snapshot, toy_restore, toy_settle, "test 1");
  Toy n;
  ToyWorld dst;
  n.context = dst.w.ctx;
  ASSERT_EQ(grcore_context_register(dst.w.ctx, &nameless, &n), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(dst.a.check + dst.a.apply, 0);
}

TEST(Snapshot, TheWriterRefusesAWriteOverTheCapAndOneThatWouldOverflowTheTotal) {
  struct Cap {
    static GRCORE_Result snapshot(
        GRCORE_Context *, void * value, GRCORE_SnapshotWriter * w) {
      auto * out = static_cast<std::vector<GRCORE_Result> *>(value);
      const char dummy = 0;
      out->push_back(grcore_snapshot_writer_write(
          w, &dummy, GRCORE_SNAPSHOT_MAX_BYTES + 1)); // larger than the cap
      out->push_back(grcore_snapshot_writer_write(w, &dummy, 1));
      // total + size would pass the cap: size alone is under it.
      out->push_back(grcore_snapshot_writer_write(
          w, &dummy, GRCORE_SNAPSHOT_MAX_BYTES));
      return GRCORE_OK;
    }
    static GRCORE_Result restore(GRCORE_Context *, void *,
        GRCORE_SnapshotReader *, void *, GRCORE_RestoreMode) {
      return GRCORE_OK;
    }
    static GRCORE_Result settle(
        GRCORE_Context *, void *, void *, GRCORE_SettleMode) {
      return GRCORE_OK;
    }
  };
  static const GRCORE_Key k = GRCORE_KEY_INIT("cap", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
      nullptr, nullptr, Cap::snapshot, Cap::restore, Cap::settle, "test 1");
  std::vector<GRCORE_Result> seen;
  RunWorld a;
  ASSERT_EQ(grcore_context_register(a.ctx, &k, &seen), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(a.ctx, nullptr, &t.s), GRCORE_OK);
  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[0], GRCORE_ERR_LIMIT);
  EXPECT_EQ(seen[1], GRCORE_OK);
  EXPECT_EQ(seen[2], GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_snapshot_size(t.s), 1u);
}

/* ---- the byte form (RC-17, RC-46) -------------------------------------- */

namespace {

std::vector<unsigned char> bytes_of(const GRCORE_Snapshot * s) {
  size_t size = 0;
  const void * p = grcore_snapshot_bytes(s, &size);
  EXPECT_NE(p, nullptr);
  const auto * b = static_cast<const unsigned char *>(p);
  return std::vector<unsigned char>(b, b + size);
}

GRCORE_Result from(const std::vector<unsigned char> & b, GRCORE_Snapshot ** out,
    const char ** reason = nullptr, const GRCORE_Allocator * a = nullptr) {
  return grcore_snapshot_from_bytes(b.data(), b.size(), a, out, reason);
}

/* Where each part of the container starts, found by reading it as the format
 * says, so a test can change one field and know which. */
struct Layout {
  size_t kind = 8, version = 10, producer = 12, build = 0, core = 0, count = 0,
         first_blob = 0;
  explicit Layout(const std::vector<unsigned char> & b) {
    build = producer + 1 + b[producer];
    core = build + 1 + b[build];
    count = core + 45;
    first_blob = count + 4;
  }
};

/* A second engine's key: a test-only engine with its own build identity. */
struct EngineTwo {
  std::vector<uint64_t> values;
  const char * refuse = nullptr;
  int applied = 0;
  int restore_calls = 0; // every call, CHECK included
};

GRCORE_Result two_snapshot(GRCORE_Context *, void * v, GRCORE_SnapshotWriter * w) {
  auto * e = static_cast<EngineTwo *>(v);
  if (e->refuse != nullptr) {
    grcore_snapshot_writer_refuse(w, e->refuse);
    return GRCORE_ERR_INVALID;
  }
  GRCORE_Result r = grcore_snapshot_writer_u32(w, static_cast<uint32_t>(e->values.size()));
  for (size_t i = 0; r == GRCORE_OK && i < e->values.size(); i++) {
    r = grcore_snapshot_writer_u64(w, e->values[i]);
  }
  return r;
}

GRCORE_Result two_restore(GRCORE_Context *, void * v, GRCORE_SnapshotReader * r,
    void *, GRCORE_RestoreMode mode) {
  auto * e = static_cast<EngineTwo *>(v);
  e->restore_calls++;
  uint32_t n = 0;
  GRCORE_Result res = grcore_snapshot_reader_u32(r, &n);
  if (res == GRCORE_OK && n > grcore_snapshot_reader_remaining(r) / 8) {
    grcore_snapshot_reader_fail(r, "more values than the blob holds");
    res = GRCORE_ERR_CORRUPT;
  }
  std::vector<uint64_t> values(res == GRCORE_OK ? n : 0);
  for (uint32_t i = 0; res == GRCORE_OK && i < n; i++) {
    res = grcore_snapshot_reader_u64(r, &values[i]);
  }
  if (res == GRCORE_OK && grcore_snapshot_reader_remaining(r) != 0) {
    grcore_snapshot_reader_fail(r, "bytes after the values");
    res = GRCORE_ERR_CORRUPT;
  }
  if (res != GRCORE_OK || mode == GRCORE_RESTORE_CHECK) {
    return res;
  }
  e->values = values;
  e->applied++;
  return GRCORE_OK;
}

GRCORE_Result two_settle(GRCORE_Context *, void * v, void *, GRCORE_SettleMode mode) {
  if (mode == GRCORE_SETTLE_ABANDON) {
    static_cast<EngineTwo *>(v)->values.clear();
  }
  return GRCORE_OK;
}

const GRCORE_Key kEngineTwo = GRCORE_KEY_INIT("engine-two", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle,
    "engine-two build 1");
/* The same engine, as another build of it would define its key. */
const GRCORE_Key kEngineTwoBuild2 = GRCORE_KEY_INIT("engine-two", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle,
    "engine-two build 2");

GRCORE_SnapshotFailure failure_of(GRCORE_Context * c) {
  GRCORE_SnapshotFailure f = {};
  EXPECT_EQ(grcore_context_snapshot_failure(c, &f), GRCORE_OK);
  return f;
}

bool holds_word(const std::vector<unsigned char> & b, uint64_t word) {
  for (size_t i = 0; i + 8 <= b.size(); i++) {
    if (get_le(b.data() + i, 8) == word) {
      return true;
    }
    uint64_t native;
    std::memcpy(&native, b.data() + i, 8);
    if (native == word) {
      return true;
    }
  }
  return false;
}

} // namespace

TEST(SnapshotBytes, ARoundTripThroughBytesRestoresAndTakesAgainToTheSameBytes) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<unsigned char> bytes = bytes_of(t.s);
  Taken read;
  ASSERT_EQ(from(bytes, &read.s), GRCORE_OK);
  EXPECT_EQ(bytes_of(read.s), bytes);
  EXPECT_EQ(grcore_snapshot_blob_count(read.s), 2u);
  EXPECT_EQ(grcore_snapshot_size(read.s), grcore_snapshot_size(t.s));

  ToyWorld dst;
  ASSERT_EQ(grcore_context_restore(dst.w.ctx, read.s, nullptr), GRCORE_OK);
  EXPECT_EQ(dst.a.values, src.a.values);
  EXPECT_EQ(dst.a.tag, "alpha");
  EXPECT_EQ(dst.b.values, src.b.values);
  Taken again;
  ASSERT_EQ(grcore_context_snapshot(dst.w.ctx, nullptr, &again.s), GRCORE_OK);
  EXPECT_EQ(bytes_of(again.s), bytes) << "the form is canonical: the same state, the same bytes";
}

TEST(SnapshotBytes, ThePrefixCoreSectionAndBlobsAreLittleEndianAtTheirPlaces) {
  RunWorld w(UINT64_C(0x1122334455667788), UINT64_C(0x0000A1A2A3A4A5A6),
      GRCORE_DEFAULT_MEMORY_RESERVE, 0x313233, 0x414243);
  Toy a;
  a.name = "a";
  a.context = w.ctx;
  a.values = {UINT64_C(0x0807060504030201)};
  a.tag = "t";
  ASSERT_EQ(grcore_context_register(w.ctx, &kToyA, &a), GRCORE_OK);
  grcore_context_charge_fuel(w.ctx, UINT64_C(0x0102030405));
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<unsigned char> b = bytes_of(t.s);
  Layout at(b);
  ASSERT_GE(b.size(), at.first_blob);
  EXPECT_EQ(std::memcmp(b.data(), "GRCSNAP\1", 8), 0);
  EXPECT_EQ(get_le(b.data() + at.kind, 2), 1u);
  EXPECT_EQ(get_le(b.data() + at.version, 2), 1u);
  std::string producer(reinterpret_cast<const char *>(b.data() + at.producer + 1), b[at.producer]);
  EXPECT_EQ(producer.rfind("ghoti.io runtime-core ", 0), 0u) << producer;
  EXPECT_EQ(b[at.build], 64u) << "a SHA-256 in hex";
  EXPECT_EQ(b[at.core], 0u) << "parked: no flag";
  EXPECT_EQ(get_le(b.data() + at.core + 1, 4), 0u);
  EXPECT_EQ(get_le(b.data() + at.core + 5, 8), UINT64_C(0x0102030405)) << "fuel used";
  EXPECT_EQ(get_le(b.data() + at.core + 13, 8), UINT64_C(0x1122334455667788)) << "fuel limit";
  EXPECT_EQ(get_le(b.data() + at.core + 21, 8), UINT64_C(0x0000A1A2A3A4A5A6)) << "memory limit";
  EXPECT_EQ(get_le(b.data() + at.core + 29, 8), 0x313233u) << "guest depth limit";
  EXPECT_EQ(get_le(b.data() + at.core + 37, 8), 0x414243u) << "native depth limit";
  EXPECT_EQ(get_le(b.data() + at.count, 4), 1u);
  size_t p = at.first_blob;
  EXPECT_EQ(get_le(b.data() + p, 2), 5u);
  EXPECT_EQ(std::memcmp(b.data() + p + 2, "toy-a", 5), 0);
  EXPECT_EQ(b[p + 7], 6u) << "the key's identity, \"test 1\"";
  EXPECT_EQ(std::memcmp(b.data() + p + 8, "test 1", 6), 0);
  p += 6;
  // count u64 | value u64 | string length u64 | "t\0"
  EXPECT_EQ(get_le(b.data() + p + 8, 8), 8u + 8u + 8u + 2u);
  EXPECT_EQ(get_le(b.data() + p + 16, 8), 1u);
  EXPECT_EQ(get_le(b.data() + p + 24, 8), UINT64_C(0x0807060504030201));
  EXPECT_EQ(p + 16 + 26, b.size()) << "nothing after the last blob";
  EXPECT_EQ(grcore_snapshot_fuel_used(t.s), UINT64_C(0x0102030405));
}

TEST(SnapshotBytes, EveryTruncationIsCorruptAndAByteMoreIsToo) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<unsigned char> b = bytes_of(t.s);
  for (size_t n = 0; n < b.size(); n++) {
    std::vector<unsigned char> cut(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n));
    GRCORE_Snapshot * s = nullptr;
    const char * reason = nullptr;
    ASSERT_EQ(from(cut, &s, &reason), GRCORE_ERR_CORRUPT) << n;
    EXPECT_EQ(s, nullptr);
    EXPECT_NE(reason, nullptr) << n;
  }
  b.push_back(0);
  GRCORE_Snapshot * s = nullptr;
  const char * reason = nullptr;
  EXPECT_EQ(from(b, &s, &reason), GRCORE_ERR_CORRUPT);
  EXPECT_STREQ(reason, "bytes after the last blob");
}

TEST(SnapshotBytes, AnotherKindVersionProducerOrBuildIsUnsupportedNotCorrupt) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  const std::vector<unsigned char> good = bytes_of(t.s);
  Layout at(good);
  struct Case {
    const char * what;
    std::function<void(std::vector<unsigned char> &)> change;
    GRCORE_Result want;
    const char * reason;
  };
  std::vector<Case> cases = {
      {"kind 2", [&](auto & b) { put_le(b.data() + at.kind, 2, 2); }, GRCORE_ERR_UNSUPPORTED,
          "another kind of container"},
      {"version 2", [&](auto & b) { put_le(b.data() + at.version, 2, 2); },
          GRCORE_ERR_UNSUPPORTED, "a later format version"},
      {"version 0", [&](auto & b) { put_le(b.data() + at.version, 0, 2); }, GRCORE_ERR_CORRUPT,
          "format version zero"},
      {"producer", [&](auto & b) { b[at.producer + 1] ^= 0x20; }, GRCORE_ERR_UNSUPPORTED,
          "another producer"},
      {"build", [&](auto & b) { b[at.build + 1] ^= 0x01; }, GRCORE_ERR_UNSUPPORTED,
          "another build of runtime-core"},
      {"magic", [&](auto & b) { b[7] = 2; }, GRCORE_ERR_CORRUPT, "not a context snapshot"},
      {"reserved flag", [&](auto & b) { b[at.core] = 2; }, GRCORE_ERR_CORRUPT,
          "a malformed core section"},
      {"a line while parked", [&](auto & b) { put_le(b.data() + at.core + 1, 7, 4); },
          GRCORE_ERR_CORRUPT, "a malformed core section"},
      {"a line past int", [&](auto & b) {
         b[at.core] = 1;
         put_le(b.data() + at.core + 1, UINT64_C(0x80000000), 4);
       },
          GRCORE_ERR_CORRUPT, "a malformed core section"},
      {"too many blobs", [&](auto & b) { put_le(b.data() + at.count, GRCORE_SNAPSHOT_MAX_BLOBS + 1, 4); },
          GRCORE_ERR_LIMIT, "more blobs than a snapshot holds"},
      {"a count past the end", [&](auto & b) { put_le(b.data() + at.count, 1000, 4); },
          GRCORE_ERR_CORRUPT, "a blob count past the end"},
      {"a nameless blob", [&](auto & b) { put_le(b.data() + at.first_blob, 0, 2); },
          GRCORE_ERR_CORRUPT, "a blob with no name"},
      {"a NUL in a name", [&](auto & b) { b[at.first_blob + 3] = 0; }, GRCORE_ERR_CORRUPT,
          "a NUL in a blob's name"},
      {"a data length past the end", [&](auto & b) {
         put_le(b.data() + at.first_blob + 2 + 5 + 1 + 6, UINT64_C(1) << 40, 8);
       },
          GRCORE_ERR_CORRUPT, "a blob longer than the bytes"},
  };
  for (const Case & c : cases) {
    std::vector<unsigned char> b = good;
    c.change(b);
    GRCORE_Snapshot * s = nullptr;
    const char * reason = nullptr;
    EXPECT_EQ(from(b, &s, &reason), c.want) << c.what;
    EXPECT_EQ(s, nullptr) << c.what;
    EXPECT_STREQ(reason, c.reason) << c.what;
  }
  // Two blobs of one name: "toy-b" made "toy-a", the same length.
  std::vector<unsigned char> b = good;
  // name length, "toy-a", identity length, "test 1", data length, data
  size_t length_at = at.first_blob + 2 + 5 + 1 + 6;
  size_t second = length_at + 8 + get_le(b.data() + length_at, 8);
  ASSERT_EQ(std::memcmp(b.data() + second + 2, "toy-b", 5), 0);
  b[second + 6] = 'a';
  GRCORE_Snapshot * s = nullptr;
  const char * reason = nullptr;
  EXPECT_EQ(from(b, &s, &reason), GRCORE_ERR_CORRUPT);
  EXPECT_STREQ(reason, "two blobs of one name");
  // The control: the unchanged bytes read.
  ASSERT_EQ(from(good, &s, &reason), GRCORE_OK);
  EXPECT_EQ(reason, nullptr);
  grcore_snapshot_release(s);
}

TEST(SnapshotBytes, EveryByteChangedIsRefusedOrRestoresAndARefusalChangesNothing) {
  ToyWorld src;
  src.fill();
  EngineTwo two;
  two.values = {5, 6, 7};
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kEngineTwo, &two), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  const std::vector<unsigned char> good = bytes_of(t.s);
  size_t read = 0, restored = 0;
  for (size_t i = 0; i < good.size(); i++) {
    for (unsigned char mask : {0x01, 0x80, 0xFF}) {
      std::vector<unsigned char> b = good;
      b[i] ^= mask;
      GRCORE_Snapshot * s = nullptr;
      GRCORE_Result r = from(b, &s);
      ASSERT_TRUE(r == GRCORE_OK || r == GRCORE_ERR_CORRUPT || r == GRCORE_ERR_UNSUPPORTED ||
          r == GRCORE_ERR_LIMIT) << i << " " << r;
      if (r != GRCORE_OK) {
        continue;
      }
      read++;
      ToyWorld dst;
      EngineTwo d;
      ASSERT_EQ(grcore_context_register(dst.w.ctx, &kEngineTwo, &d), GRCORE_OK);
      GRCORE_Result rr = grcore_context_restore(dst.w.ctx, s, nullptr);
      grcore_snapshot_release(s);
      if (rr == GRCORE_OK) {
        restored++;
        continue;
      }
      EXPECT_TRUE(rr == GRCORE_ERR_CORRUPT || rr == GRCORE_ERR_UNSUPPORTED ||
          rr == GRCORE_ERR_INVALID) << i << " " << rr;
      EXPECT_TRUE(dst.a.values.empty() && dst.b.values.empty() && d.values.empty()) << i;
      EXPECT_NE(failure_of(dst.w.ctx).result, GRCORE_OK);
    }
  }
  EXPECT_GT(read, 0u) << "the control: some changes land in data a reader accepts";
  EXPECT_GT(restored, 0u);
}

TEST(SnapshotBytes, AnotherBuildsBlobIsUnsupportedNamingItsKeyAndChangesNothing) {
  RunWorld src;
  EngineTwo two;
  two.values = {1, 2};
  ASSERT_EQ(grcore_context_register(src.ctx, &kEngineTwo, &two), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &t.s), GRCORE_OK);
  Taken read;
  ASSERT_EQ(from(bytes_of(t.s), &read.s), GRCORE_OK);

  // The destination is another build of the same engine: its key has the
  // same name and another identity. Core refuses before any hook runs.
  RunWorld dst;
  EngineTwo other;
  ASSERT_EQ(grcore_context_register(dst.ctx, &kEngineTwoBuild2, &other), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, read.s, nullptr), GRCORE_ERR_UNSUPPORTED);
  GRCORE_SnapshotFailure f = failure_of(dst.ctx);
  EXPECT_EQ(f.result, GRCORE_ERR_UNSUPPORTED);
  EXPECT_STREQ(f.key, "engine-two");
  EXPECT_STREQ(f.reason, "a blob written by another build of its key");
  EXPECT_EQ(other.restore_calls, 0) << "no hook reads another build's blob";
  EXPECT_TRUE(other.values.empty());

  // The control: the same build restores, and the record is cleared.
  RunWorld same;
  EngineTwo again;
  ASSERT_EQ(grcore_context_register(same.ctx, &kEngineTwo, &again), GRCORE_OK);
  ASSERT_EQ(grcore_context_restore(same.ctx, read.s, nullptr), GRCORE_OK);
  EXPECT_EQ(again.values, two.values);
  EXPECT_EQ(failure_of(same.ctx).result, GRCORE_OK);
  EXPECT_EQ(failure_of(same.ctx).key, nullptr);

  // The blob carries the key's identity, not one a hook chose.
  std::vector<unsigned char> b = bytes_of(t.s);
  const std::string id = "engine-two build 1";
  EXPECT_NE(std::search(b.begin(), b.end(), id.begin(), id.end()), b.end());
}

TEST(SnapshotBytes, ARestoreThatSucceedsClearsTheRecordAFailedOneLeftOnTheSameContext) {
  RunWorld src;
  EngineTwo two;
  two.values = {7, 8};
  ASSERT_EQ(grcore_context_register(src.ctx, &kEngineTwo, &two), GRCORE_OK);
  Taken good;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &good.s), GRCORE_OK);
  // The blob's data is its value count and the values, so it ends the bytes.
  std::vector<unsigned char> b = bytes_of(good.s);
  size_t count_at = b.size() - (4 + 8 * two.values.size());
  ASSERT_EQ(get_le(b.data() + count_at, 4), two.values.size());
  put_le(b.data() + count_at, two.values.size() + 1, 4);
  Taken bad;
  ASSERT_EQ(from(b, &bad.s), GRCORE_OK) << "the container is sound; the key's data is not";

  RunWorld dst;
  EngineTwo d;
  ASSERT_EQ(grcore_context_register(dst.ctx, &kEngineTwo, &d), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, bad.s, nullptr), GRCORE_ERR_CORRUPT);
  EXPECT_STREQ(failure_of(dst.ctx).key, "engine-two");
  EXPECT_STREQ(failure_of(dst.ctx).reason, "more values than the blob holds");
  ASSERT_EQ(grcore_context_restore(dst.ctx, good.s, nullptr), GRCORE_OK)
      << "a refused restore left the destination as it was";
  EXPECT_EQ(d.values, two.values);
  EXPECT_EQ(failure_of(dst.ctx).result, GRCORE_OK);
  EXPECT_EQ(failure_of(dst.ctx).key, nullptr);
  EXPECT_EQ(failure_of(dst.ctx).reason, nullptr);
}

TEST(SnapshotBytes, ASecondEnginesKeyThatRefusesTheTakeIsNamedInTheFailureRecord) {
  ToyWorld src;
  EngineTwo two;
  two.refuse = "an opaque host frame";
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kEngineTwo, &two), GRCORE_OK);
  TrackingAllocator a;
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(src.w.ctx, &a.vtable, &out), GRCORE_ERR_INVALID);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(a.live, 0) << "the partial snapshot is freed";
  GRCORE_SnapshotFailure f = failure_of(src.w.ctx);
  EXPECT_EQ(f.result, GRCORE_ERR_INVALID);
  EXPECT_STREQ(f.key, "engine-two");
  EXPECT_STREQ(f.reason, "an opaque host frame");
  two.refuse = nullptr;
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  EXPECT_EQ(failure_of(src.w.ctx).result, GRCORE_OK) << "a take that succeeds clears it";
  EXPECT_EQ(failure_of(src.w.ctx).reason, nullptr);
}

TEST(SnapshotBytes, ARefusalOfTheCoresOwnNamesNoKeyAndGivesAReason) {
  ToyWorld w;
  uint64_t id = 0;
  ASSERT_EQ(grcore_context_fuel_scope_open(w.w.ctx, 100, GRCORE_SCOPE_POLICY_UNWIND, &id),
      GRCORE_OK);
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, &out), GRCORE_ERR_INVALID);
  GRCORE_SnapshotFailure f = failure_of(w.w.ctx);
  EXPECT_EQ(f.result, GRCORE_ERR_INVALID);
  EXPECT_EQ(f.key, nullptr);
  EXPECT_STREQ(f.reason, "a budget scope or nested activation is open");
  ASSERT_EQ(grcore_context_fuel_scope_close(w.w.ctx, id), GRCORE_OK);

  // A restore's mismatch is named too: a destination key with no blob.
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, &t.s), GRCORE_OK);
  ToyWorld dst;
  EngineTwo extra;
  ASSERT_EQ(grcore_context_register(dst.w.ctx, &kEngineTwo, &extra), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_STREQ(failure_of(dst.w.ctx).reason, "a destination key with no blob");
}

TEST(SnapshotBytes, TheFailureRecordIsTheOwnersAndAnArgumentRefusalLeavesIt) {
  ToyWorld w;
  GRCORE_SnapshotFailure f;
  EXPECT_EQ(grcore_context_snapshot_failure(nullptr, &f), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_snapshot_failure(w.w.ctx, nullptr), GRCORE_ERR_INVALID);
  EngineTwo two;
  two.refuse = "refused";
  ASSERT_EQ(grcore_context_register(w.w.ctx, &kEngineTwo, &two), GRCORE_OK);
  GRCORE_Snapshot * out = nullptr;
  ASSERT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, &out), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_snapshot(w.w.ctx, nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_STREQ(failure_of(w.w.ctx).reason, "refused") << "a NULL argument changes nothing";
  GRCORE_Result off = GRCORE_OK;
  std::thread([&] { off = grcore_context_snapshot_failure(w.w.ctx, &f); }).join();
  EXPECT_EQ(off, GRCORE_ERR_INVALID);
}

TEST(SnapshotBytes, FromBytesChecksItsArgumentsAndEveryAllocationFailureLeaksNothing) {
  GRCORE_Snapshot * s = nullptr;
  EXPECT_EQ(grcore_snapshot_from_bytes(nullptr, 4, nullptr, &s, nullptr), GRCORE_ERR_INVALID);
  unsigned char one = 0;
  EXPECT_EQ(grcore_snapshot_from_bytes(&one, 1, nullptr, nullptr, nullptr), GRCORE_ERR_INVALID);
  const char * reason = nullptr;
  EXPECT_EQ(grcore_snapshot_from_bytes(nullptr, 0, nullptr, &s, &reason), GRCORE_ERR_CORRUPT);
  EXPECT_EQ(s, nullptr);
  size_t size = 1;
  EXPECT_EQ(grcore_snapshot_bytes(nullptr, &size), nullptr);
  EXPECT_EQ(size, 1u);

  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<unsigned char> b = bytes_of(t.s);
  bool reached = false;
  for (long n = 1; !reached; n++) {
    ASSERT_LT(n, 100);
    TrackingAllocator a;
    a.fail_at = n;
    GRCORE_Snapshot * out = nullptr;
    GRCORE_Result r = from(b, &out, nullptr, &a.vtable);
    if (r == GRCORE_OK) {
      reached = true;
      grcore_snapshot_release(out);
    } else {
      EXPECT_EQ(r, GRCORE_ERR_OOM) << n;
      EXPECT_EQ(out, nullptr);
    }
    EXPECT_EQ(a.live, 0) << n;
  }
  // And a take: each of its allocations refused in turn.
  reached = false;
  for (long n = 1; !reached; n++) {
    ASSERT_LT(n, 100);
    TrackingAllocator a;
    a.fail_at = n;
    GRCORE_Snapshot * out = nullptr;
    GRCORE_Result r = grcore_context_snapshot(src.w.ctx, &a.vtable, &out);
    if (r == GRCORE_OK) {
      reached = true;
      EXPECT_EQ(bytes_of(out), b);
      grcore_snapshot_release(out);
    } else {
      EXPECT_EQ(r, GRCORE_ERR_OOM) << n;
      EXPECT_EQ(failure_of(src.w.ctx).result, GRCORE_ERR_OOM);
    }
    EXPECT_EQ(a.live, 0) << n;
  }
}

TEST(SnapshotBytes, TheBytesHoldNoAddressAndAPlantedOneIsSeen) {
  ToyWorld src;
  src.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &t.s), GRCORE_OK);
  std::vector<unsigned char> b = bytes_of(t.s);
  const std::vector<uint64_t> addresses = {
      reinterpret_cast<uintptr_t>(src.w.ctx), reinterpret_cast<uintptr_t>(src.w.group),
      reinterpret_cast<uintptr_t>(&src.a), reinterpret_cast<uintptr_t>(&src.b),
      reinterpret_cast<uintptr_t>(t.s), reinterpret_cast<uintptr_t>(&kToyA)};
  for (uint64_t address : addresses) {
    EXPECT_FALSE(holds_word(b, address)) << std::hex << address;
  }
  // The control: a key that writes an address is caught by the same scan.
  ToyWorld planted;
  planted.a.values = {reinterpret_cast<uintptr_t>(planted.w.ctx)};
  Taken p;
  ASSERT_EQ(grcore_context_snapshot(planted.w.ctx, nullptr, &p.s), GRCORE_OK);
  EXPECT_TRUE(holds_word(bytes_of(p.s), reinterpret_cast<uintptr_t>(planted.w.ctx)));
}

TEST(SnapshotBytes, AKeyThatIsSnapshotStateWithoutHooksRefusesTheTakeAndARestoreNamingIt) {
  // An engine's key that says its state belongs in a snapshot and has no
  // hooks to write it: the take, and a restore into such a context, refuse.
  static const GRCORE_Key kHookless = GRCORE_KEY_INIT("engine-three", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, "engine-three build 1");
  // The control: a host's key, with no identity, is left out as ever.
  static const GRCORE_Key kHostKey = GRCORE_KEY_INIT("host-three", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
  int state = 0;
  {
    ToyWorld host;
    host.fill();
    ASSERT_EQ(grcore_context_register(host.w.ctx, &kHostKey, &state), GRCORE_OK);
    Taken t;
    ASSERT_EQ(grcore_context_snapshot(host.w.ctx, nullptr, &t.s), GRCORE_OK);
    EXPECT_EQ(grcore_snapshot_blob_count(t.s), 2u);
  }
  ToyWorld src;
  src.fill();
  ASSERT_EQ(grcore_context_register(src.w.ctx, &kHookless, &state), GRCORE_OK);
  GRCORE_Snapshot * out = nullptr;
  EXPECT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &out), GRCORE_ERR_INVALID);
  EXPECT_EQ(out, nullptr);
  GRCORE_SnapshotFailure f = failure_of(src.w.ctx);
  EXPECT_EQ(f.result, GRCORE_ERR_INVALID);
  EXPECT_STREQ(f.key, "engine-three");
  EXPECT_STREQ(f.reason, "a key whose state a snapshot needs has no snapshot hooks");

  ToyWorld plain;
  plain.fill();
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(plain.w.ctx, nullptr, &t.s), GRCORE_OK);
  {
    ToyWorld dst;
    ASSERT_EQ(grcore_context_register(dst.w.ctx, &kHostKey, &state), GRCORE_OK);
    ASSERT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_OK)
        << "the control: a host key in the destination is fine";
  }
  ToyWorld dst;
  ASSERT_EQ(grcore_context_register(dst.w.ctx, &kHookless, &state), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.w.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_STREQ(failure_of(dst.w.ctx).key, "engine-three");
  EXPECT_TRUE(dst.a.values.empty());
}

TEST(SnapshotBytes, AHookedKeyWithoutAnIdentityOrWithAnUnusableOneRefusesTheTake) {
  static const std::string long_id(256, 'x');
  const GRCORE_Key none = GRCORE_KEY_INIT("no-id", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
      nullptr, nullptr, two_snapshot, two_restore, two_settle, nullptr);
  const GRCORE_Key empty = GRCORE_KEY_INIT("empty-id", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle, "");
  const GRCORE_Key too_long = GRCORE_KEY_INIT("long-id", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle,
      long_id.c_str());
  const std::string max_id(255, 'x');
  const GRCORE_Key longest = GRCORE_KEY_INIT("longest-id", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle,
      max_id.c_str());
  for (const GRCORE_Key * k : {&none, &empty, &too_long}) {
    RunWorld w;
    EngineTwo e;
    ASSERT_EQ(grcore_context_register(w.ctx, k, &e), GRCORE_OK);
    GRCORE_Snapshot * out = nullptr;
    EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &out), GRCORE_ERR_INVALID) << k->name;
    EXPECT_STREQ(failure_of(w.ctx).key, k->name);
    EXPECT_STREQ(failure_of(w.ctx).reason,
        "a key whose hooks, name or identity a snapshot cannot hold");
  }
  // The control: 255 bytes fit, and the restore accepts what it wrote.
  RunWorld w;
  EngineTwo e;
  ASSERT_EQ(grcore_context_register(w.ctx, &longest, &e), GRCORE_OK);
  Taken t;
  ASSERT_EQ(grcore_context_snapshot(w.ctx, nullptr, &t.s), GRCORE_OK);
  RunWorld dst;
  EngineTwo d;
  ASSERT_EQ(grcore_context_register(dst.ctx, &longest, &d), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, t.s, nullptr), GRCORE_OK);
  // A destination key of the blob's name without an identity refuses the
  // restore.
  const GRCORE_Key longest_none = GRCORE_KEY_INIT("longest-id", GRCORE_CARDINALITY_ONE,
      GRCORE_PHASE_NONE, nullptr, nullptr, two_snapshot, two_restore, two_settle, nullptr);
  RunWorld bad;
  EngineTwo b;
  ASSERT_EQ(grcore_context_register(bad.ctx, &longest_none, &b), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(bad.ctx, t.s, nullptr), GRCORE_ERR_INVALID);
  EXPECT_STREQ(failure_of(bad.ctx).reason, "a key whose hooks or identity are incomplete");
  EXPECT_EQ(b.restore_calls, 0);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
