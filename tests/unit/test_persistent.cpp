/**
 * @file
 *
 * The persistent-handle table (RC-6): one past the limit refused, the table's
 * growth on the context's memory meter and refused by it with nothing
 * changed, release and revoke each making a token stale and told apart by
 * its status, another context's token and a reused slot's old token refused,
 * live entries enumerated as roots and rewritten, the young list, and
 * snapshots and restores refused while one is live.
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/persistent.h>

#include "../../src/b/options_internal.h"

#include <cstdint>
#include <vector>

namespace {

struct Seen {
  std::vector<uint64_t> words;
  std::vector<const GRCORE_ValueCodec *> codecs;
  GRCORE_Context * ctx = nullptr;
  uint64_t rewrite_add = 0;
};

GRCORE_RootVisitor visitor_for(Seen * seen) {
  GRCORE_RootVisitor v;
  v.user = seen;
  v.slot = [](void * user, uint64_t * slot) {
    auto * s = static_cast<Seen *>(user);
    s->words.push_back(*slot);
    s->codecs.push_back(grcore_context_root_codec(s->ctx));
    *slot += s->rewrite_add;
  };
  v.range = nullptr;
  return v;
}

const GRCORE_ValueCodec kCodec = {3, 1, ~UINT64_C(3), 0, 0};

struct Snap {
  GRCORE_Snapshot * s = nullptr;
  ~Snap() { grcore_snapshot_release(s); }
};

} // namespace

TEST(Persistent, TheLimitIsAnOptionAndOnePastItIsRefused) {
  GRCORE_Options * o = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_persistent_limit(o), GRCORE_PERSISTENT_LIMIT_DEFAULT);
  EXPECT_EQ(grcore_options_get_persistent_limit(nullptr), 4096u);
  EXPECT_EQ(grcore_options_set_persistent_limit(o, GRCORE_PERSISTENT_LIMIT_MAX + 1), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_options_get_persistent_limit(o), GRCORE_PERSISTENT_LIMIT_DEFAULT) << "unchanged";
  EXPECT_EQ(grcore_options_set_persistent_limit(o, GRCORE_PERSISTENT_LIMIT_MAX), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_persistent_limit(o, 0), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_persistent_limit(o), GRCORE_PERSISTENT_LIMIT_DEFAULT) << "0 is the default";
  ASSERT_EQ(grcore_options_set_persistent_limit(o, 3), GRCORE_OK);
  GRCORE_Options * copy = nullptr;
  ASSERT_EQ(grcore_options_clone(o, nullptr, &copy), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_persistent_limit(copy), 3u) << "a clone keeps it";
  GRCORE_Group * g = nullptr;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g, copy, &c), GRCORE_OK);
  grcore_options_destroy(o);
  grcore_options_destroy(copy);
  EXPECT_EQ(grcore_context_persistent_limit(c), 3u) << "copied into the context";
  GRCORE_Persistent p[4];
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(grcore_persistent_create(c, nullptr, 100 + i, &p[i]), GRCORE_OK);
  }
  EXPECT_EQ(grcore_persistent_create(c, nullptr, 103, &p[3]), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_persistent_live_count(c), 3u);
  ASSERT_EQ(grcore_persistent_release(c, p[0]), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_create(c, nullptr, 103, &p[3]), GRCORE_OK) << "a release makes room";
  // Lowered below the live count: new ones refused, none revoked.
  ASSERT_EQ(grcore_context_set_persistent_limit(c, 1), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_live_count(c), 3u);
  EXPECT_EQ(grcore_persistent_status(c, p[1]), GRCORE_PERSISTENT_LIVE);
  GRCORE_Persistent extra;
  EXPECT_EQ(grcore_persistent_create(c, nullptr, 9, &extra), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_set_persistent_limit(c, GRCORE_PERSISTENT_LIMIT_MAX + 1), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_persistent_limit(c), 1u);
  ASSERT_EQ(grcore_context_set_persistent_limit(c, 0), GRCORE_OK);
  EXPECT_EQ(grcore_context_persistent_limit(c), GRCORE_PERSISTENT_LIMIT_DEFAULT);
  EXPECT_EQ(grcore_persistent_create(c, nullptr, 9, &extra), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  ASSERT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(Persistent, GetSetAndManyEntriesThroughGrowthAndSlotReuse) {
  RunWorld w;
  std::vector<GRCORE_Persistent> p(100);
  for (uint64_t i = 0; i < 100; i++) {
    ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, i * 8, &p[i]), GRCORE_OK);
    EXPECT_NE(p[i].generation, 0u);
    EXPECT_EQ(p[i].reserved, 0u);
  }
  for (uint64_t i = 0; i < 100; i++) {
    uint64_t word = 1;
    ASSERT_EQ(grcore_persistent_get(w.ctx, p[i], &word), GRCORE_OK);
    EXPECT_EQ(word, i * 8);
  }
  ASSERT_EQ(grcore_persistent_set(w.ctx, p[7], 777), GRCORE_OK);
  uint64_t word = 0;
  ASSERT_EQ(grcore_persistent_get(w.ctx, p[7], &word), GRCORE_OK);
  EXPECT_EQ(word, 777u);
  // Release two and reuse their slots: the old tokens stay stale.
  ASSERT_EQ(grcore_persistent_release(w.ctx, p[10]), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_release(w.ctx, p[20]), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_release(w.ctx, p[20]), GRCORE_ERR_INVALID) << "twice";
  GRCORE_Persistent a, b;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1, &a), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 2, &b), GRCORE_OK);
  EXPECT_TRUE((a.index == 10 && b.index == 20) || (a.index == 20 && b.index == 10))
      << "freed slots are reused before the table grows";
  EXPECT_EQ(grcore_persistent_get(w.ctx, p[10], &word), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_status(w.ctx, p[20]), GRCORE_PERSISTENT_RELEASED);
  EXPECT_EQ(grcore_persistent_set(w.ctx, p[10], 5), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_live_count(w.ctx), 100u);
  // The zero token, a forged reserved word and an index past the table.
  GRCORE_Persistent zero = {0, 0, 0};
  EXPECT_EQ(grcore_persistent_status(w.ctx, zero), GRCORE_PERSISTENT_RELEASED);
  GRCORE_Persistent forged = p[30];
  forged.reserved = 1;
  EXPECT_EQ(grcore_persistent_get(w.ctx, forged, &word), GRCORE_ERR_INVALID);
  GRCORE_Persistent past = p[30];
  past.index = 1000000;
  EXPECT_EQ(grcore_persistent_get(w.ctx, past, &word), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_get(nullptr, p[30], &word), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_get(w.ctx, p[30], nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_create(w.ctx, nullptr, 0, nullptr), GRCORE_ERR_INVALID);
  GRCORE_ValueCodec bad = {1, 2, 0, 70, 0};  // tag outside its mask, shift past 63
  EXPECT_EQ(grcore_persistent_create(w.ctx, &bad, 0, &a), GRCORE_ERR_INVALID);
}

TEST(Persistent, ReleaseAndRevokeAreToldApartAndARevokedEntryHoldsNothing) {
  RunWorld w;
  GRCORE_Persistent a, b, c;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 11, &a), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 22, &b), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 33, &c), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_revoke(w.ctx, a), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_revoke(w.ctx, a), GRCORE_ERR_INVALID) << "already revoked";
  EXPECT_EQ(grcore_persistent_status(w.ctx, a), GRCORE_PERSISTENT_REVOKED);
  uint64_t word = 0;
  EXPECT_EQ(grcore_persistent_get(w.ctx, a, &word), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_set(w.ctx, a, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_live_count(w.ctx), 2u);
  EXPECT_EQ(grcore_persistent_revoked_count(w.ctx), 1u);
  Seen seen;
  seen.ctx = w.ctx;
  GRCORE_RootVisitor v = visitor_for(&seen);
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{22, 33})) << "a revoked entry roots nothing";
  EXPECT_EQ(grcore_persistent_revoke_all(w.ctx), 2u);
  EXPECT_EQ(grcore_persistent_status(w.ctx, b), GRCORE_PERSISTENT_REVOKED);
  EXPECT_EQ(grcore_persistent_live_count(w.ctx), 0u);
  EXPECT_EQ(grcore_persistent_revoked_count(w.ctx), 3u);
  EXPECT_EQ(grcore_persistent_revoke_all(w.ctx), 0u);
  // The tombstone keeps its slot until the holder releases it.
  GRCORE_Persistent d;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 44, &d), GRCORE_OK);
  EXPECT_NE(d.index, a.index);
  EXPECT_NE(d.index, b.index);
  EXPECT_NE(d.index, c.index);
  ASSERT_EQ(grcore_persistent_release(w.ctx, a), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_status(w.ctx, a), GRCORE_PERSISTENT_RELEASED);
  EXPECT_EQ(grcore_persistent_revoked_count(w.ctx), 2u);
  EXPECT_EQ(grcore_persistent_live_count(w.ctx), 1u);
  GRCORE_Persistent e;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 55, &e), GRCORE_OK);
  EXPECT_EQ(e.index, a.index) << "the released tombstone's slot is reused";
  EXPECT_EQ(grcore_persistent_status(w.ctx, a), GRCORE_PERSISTENT_RELEASED);
  EXPECT_EQ(grcore_persistent_revoked_count(w.ctx), 2u);
}

TEST(Persistent, AnotherContextsTokenIsRefused) {
  RunWorld one;
  RunWorld two;
  GRCORE_Persistent mine, theirs;
  ASSERT_EQ(grcore_persistent_create(one.ctx, nullptr, 1, &mine), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(two.ctx, nullptr, 2, &theirs), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(two.ctx, nullptr, 3, &theirs), GRCORE_OK);
  uint64_t word = 0;
  EXPECT_EQ(grcore_persistent_get(one.ctx, theirs, &word), GRCORE_ERR_INVALID)
      << "index 1 is not issued in the first context";
  // A token of the same index and generation is the one case a counter
  // cannot tell apart; the generations differ here, so it is refused.
  GRCORE_Persistent first_of_two;
  ASSERT_EQ(grcore_persistent_release(two.ctx, theirs), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(two.ctx, nullptr, 4, &first_of_two), GRCORE_OK);
  EXPECT_EQ(first_of_two.index, theirs.index);
  EXPECT_NE(first_of_two.generation, theirs.generation);
  EXPECT_EQ(grcore_persistent_release(one.ctx, first_of_two), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_live_count(one.ctx), 1u);
}

TEST(Persistent, TheTableIsOnTheMemoryMeterAndAFullMeterRefusesItsGrowth) {
  RunWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, 0);
  uint64_t before = grcore_context_memory_in_use(w.ctx);
  GRCORE_Persistent p;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1, &p), GRCORE_OK);
  uint64_t grown = grcore_context_memory_in_use(w.ctx);
  EXPECT_GT(grown, before) << "the first entry allocates the table on the meter";
  // Fill the first capacity, then make the next growth exceed the budget.
  std::vector<GRCORE_Persistent> held;
  GRCORE_Persistent q;
  while (grcore_context_memory_in_use(w.ctx) == grown) {
    ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 2, &q), GRCORE_OK);
    held.push_back(q);
    if (held.size() > 100) {
      break;
    }
  }
  EXPECT_GT(grcore_context_memory_in_use(w.ctx), grown) << "a second growth was seen";
  uint64_t live = grcore_persistent_live_count(w.ctx);
  // Count up to the next growth with a budget that cannot hold it.
  ASSERT_EQ(grcore_context_set_memory_bytes(w.ctx, grcore_context_memory_in_use(w.ctx)), GRCORE_OK);
  GRCORE_Result r = GRCORE_OK;
  uint64_t refusals = grcore_context_memory_refusals(w.ctx);
  for (int i = 0; i < 1000 && r == GRCORE_OK; i++) {
    r = grcore_persistent_create(w.ctx, nullptr, 3, &q);
    if (r == GRCORE_OK) {
      live++;
    }
  }
  EXPECT_EQ(r, GRCORE_ERR_LIMIT) << "the meter refused the growth";
  EXPECT_GT(grcore_context_memory_refusals(w.ctx), refusals);
  EXPECT_EQ(grcore_persistent_live_count(w.ctx), live) << "the refusal changed nothing";
  uint64_t word = 0;
  EXPECT_EQ(grcore_persistent_get(w.ctx, p, &word), GRCORE_OK);
  EXPECT_EQ(word, 1u);
  ASSERT_EQ(grcore_context_set_memory_bytes(w.ctx, GRCORE_UNLIMITED), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_create(w.ctx, nullptr, 3, &q), GRCORE_OK);
}

TEST(Persistent, LiveEntriesAreRootsInTheirCodecAndTheVisitorMayRewriteThem) {
  RunWorld w;
  GRCORE_Persistent a, b;
  ASSERT_EQ(grcore_persistent_create(w.ctx, &kCodec, 0x1001, &a), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 0x2000, &b), GRCORE_OK);
  Seen seen;
  seen.ctx = w.ctx;
  seen.rewrite_add = 0x10;
  GRCORE_RootVisitor v = visitor_for(&seen);
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{0x1001, 0x2000}));
  EXPECT_EQ(seen.codecs, (std::vector<const GRCORE_ValueCodec *>{&kCodec, nullptr}));
  EXPECT_EQ(grcore_context_root_codec(w.ctx), nullptr) << "reset after the table";
  uint64_t word = 0;
  ASSERT_EQ(grcore_persistent_get(w.ctx, a, &word), GRCORE_OK);
  EXPECT_EQ(word, 0x1011u) << "a moving collector's rewrite is what get returns";
  GRCORE_RootVisitor ranges_only = v;
  ranges_only.slot = nullptr;
  seen.words.clear();
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &ranges_only), GRCORE_OK);
  EXPECT_TRUE(seen.words.empty());
}

TEST(Persistent, TheYoungListHoldsOnlyWhatChangedSinceTheLastAge) {
  RunWorld w;
  GRCORE_Persistent a, b, c;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1, &a), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 2, &b), GRCORE_OK);
  Seen seen;
  seen.ctx = w.ctx;
  GRCORE_RootVisitor v = visitor_for(&seen);
  ASSERT_EQ(grcore_context_enumerate_young_persistent(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{1, 2}));
  ASSERT_EQ(grcore_persistent_age(w.ctx), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_young_count(w.ctx), 0u);
  seen.words.clear();
  ASSERT_EQ(grcore_context_enumerate_young_persistent(w.ctx, &v), GRCORE_OK);
  EXPECT_TRUE(seen.words.empty()) << "nothing changed since the age";
  ASSERT_EQ(grcore_persistent_set(w.ctx, b, 20), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_set(w.ctx, b, 21), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 3, &c), GRCORE_OK);
  EXPECT_EQ(grcore_persistent_young_count(w.ctx), 2u) << "an entry set twice is listed once";
  ASSERT_EQ(grcore_context_enumerate_young_persistent(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{21, 3}));
  // A released young entry is skipped; its reuse is listed once.
  ASSERT_EQ(grcore_persistent_release(w.ctx, c), GRCORE_OK);
  GRCORE_Persistent d;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 4, &d), GRCORE_OK);
  EXPECT_EQ(d.index, c.index);
  EXPECT_EQ(grcore_persistent_young_count(w.ctx), 2u);
  ASSERT_EQ(grcore_persistent_revoke(w.ctx, b), GRCORE_OK);
  seen.words.clear();
  ASSERT_EQ(grcore_context_enumerate_young_persistent(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{4})) << "a revoked young entry is skipped";
  // The full enumeration sees the old one too.
  seen.words.clear();
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, (std::vector<uint64_t>{1, 4}));
  // Many: the young list grows with the table.
  ASSERT_EQ(grcore_persistent_age(w.ctx), GRCORE_OK);
  for (int i = 0; i < 200; i++) {
    ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1000 + i, &d), GRCORE_OK);
  }
  EXPECT_EQ(grcore_persistent_young_count(w.ctx), 200u);
  EXPECT_EQ(grcore_context_enumerate_young_persistent(nullptr, &v), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_persistent_age(nullptr), GRCORE_ERR_INVALID);
}

TEST(Persistent, ASnapshotAndARestoreAreRefusedWhileOneIsLive) {
  RunWorld w;
  GRCORE_Persistent p;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1, &p), GRCORE_OK);
  {
    Snap snap;
    EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap.s), GRCORE_ERR_INVALID);
  }
  ASSERT_EQ(grcore_persistent_revoke(w.ctx, p), GRCORE_OK);
  Snap snap;
  ASSERT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap.s), GRCORE_OK)
      << "a revoked tombstone refuses nothing";
  RunWorld dst;
  GRCORE_Persistent held;
  ASSERT_EQ(grcore_persistent_create(dst.ctx, nullptr, 2, &held), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, snap.s, nullptr), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_persistent_release(dst.ctx, held), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(dst.ctx, snap.s, nullptr), GRCORE_OK) << "control";
}

TEST(Persistent, AnotherThreadIsRefusedAndTheTableGoesWithItsContext) {
  RunWorld w;
  GRCORE_Persistent p;
  ASSERT_EQ(grcore_persistent_create(w.ctx, nullptr, 1, &p), GRCORE_OK);
  GRCORE_Result r = GRCORE_OK;
  GRCORE_PersistentStatus st = GRCORE_PERSISTENT_LIVE;
  size_t revoked = 9;
  std::thread([&] {
    uint64_t word = 0;
    r = grcore_persistent_get(w.ctx, p, &word);
    st = grcore_persistent_status(w.ctx, p);
    revoked = grcore_persistent_revoke_all(w.ctx);
  }).join();
  EXPECT_EQ(r, GRCORE_ERR_INVALID);
  EXPECT_EQ(st, GRCORE_PERSISTENT_RELEASED);
  EXPECT_EQ(revoked, 0u);
  EXPECT_EQ(grcore_persistent_status(w.ctx, p), GRCORE_PERSISTENT_LIVE);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

TEST(Persistent, EveryLiveEntryCanBeEnumeratedWithoutTheRootSources) {
  GRCORE_Group * g = nullptr;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  GRCORE_Persistent kept, gone, revoked;
  ASSERT_EQ(grcore_persistent_create(c, &kCodec, 5, &kept), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(c, nullptr, 9, &gone), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_create(c, nullptr, 13, &revoked), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_release(c, gone), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_revoke(c, revoked), GRCORE_OK);
  ASSERT_EQ(grcore_persistent_age(c), GRCORE_OK) << "an old entry is still enumerated";
  Seen seen;
  seen.ctx = c;
  seen.rewrite_add = 4;
  GRCORE_RootVisitor v = visitor_for(&seen);
  ASSERT_EQ(grcore_context_enumerate_persistent(c, &v), GRCORE_OK);
  EXPECT_EQ(seen.words, std::vector<uint64_t>({5}));
  ASSERT_EQ(seen.codecs.size(), 1u);
  EXPECT_EQ(seen.codecs[0], &kCodec);
  EXPECT_EQ(grcore_context_root_codec(c), nullptr) << "back to none";
  uint64_t word = 0;
  ASSERT_EQ(grcore_persistent_get(c, kept, &word), GRCORE_OK);
  EXPECT_EQ(word, 9u) << "the visitor's rewrite is kept";
  EXPECT_EQ(grcore_context_enumerate_persistent(nullptr, &v), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_enumerate_persistent(c, nullptr), GRCORE_ERR_INVALID);
  GRCORE_RootVisitor none = {nullptr, nullptr, nullptr};
  EXPECT_EQ(grcore_context_enumerate_persistent(c, &none), GRCORE_OK);
  grcore_context_destroy(c);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}
