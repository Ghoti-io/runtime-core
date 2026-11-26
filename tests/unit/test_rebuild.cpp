/**
 * @file
 *
 * Rebuilding a chain of compiled frames into their guest frames in one piece
 * (AD-27, AD-28): `grcore_compiled_rebuild`, and the reservation each compiled
 * call extends.
 *
 * The JIT is not in these: the frames are built by hand (`HandStack` over
 * `HandCode`), with a guest frame pushed for each, as every compiled call
 * pushes one.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include "../../src/a/guest_internal.h"

#include <set>

namespace {

const char kOutsideBytes[64] = {};
const uintptr_t kOutside = reinterpret_cast<uintptr_t>(kOutsideBytes);

struct CodeHolder {
  HandCode code;
  explicit CodeHolder(bool dead_slot, bool foreign_identity = false)
      : code(false, dead_slot, false, foreign_identity) {}
};

/* A world with hand-built code registered for either the plain engine (which
 * converts nothing) or the converting one. Site 2 of the frame state, the word
 * at -24, has representation `rep`. */
struct RW : CodeHolder, StackWorld {
  GRCORE_EngineId conv = 0;
  GRCORE_EngineId engine = 0;
  ConvLog log;
  explicit RW(GRCORE_Representation rep = GRCORE_REPR_BITS, bool use_conv = false,
      bool dead_slot = false, const GRCORE_Allocator * allocator = nullptr,
      bool foreign_identity = false)
      : CodeHolder(dead_slot, foreign_identity),
        StackWorld(GRCORE_UNLIMITED, GRCORE_UNLIMITED, GRCORE_DEFAULT_MEMORY_RESERVE,
            GRCORE_UNLIMITED, allocator) {
    code.state[2].representation = rep;
    g_conv = &log;
    log.pool_limit = 4096;
    EXPECT_EQ(grcore_engine_register(ctx, &kConv, &conv), GRCORE_OK);
    engine = use_conv ? conv : alpha;
    EXPECT_EQ(code.add_to(ctx, engine), GRCORE_OK);
  }
  ~RW() { g_conv = nullptr; }
};

GRCORE_ActivationRef enter(GRCORE_Stack * s, GRCORE_ActivationKind kind,
    GRCORE_EngineId engine = 0) {
  GRCORE_ActivationRef ref;
  EXPECT_EQ(grcore_activation_enter(s, kind, engine, false, nullptr, &ref), GRCORE_OK);
  return ref;
}

/* n compiled frames over n guest frames. Frame d counted from the innermost is
 * stopped at site d, so it is function 100 + d and its guest frame is the
 * (n-1-d)-th from the outermost. Guest slots hold sentinels. */
struct Chain {
  HandStack st;
  size_t n;
  size_t slots;
  GRCORE_ActivationRef rec;
  std::vector<GRCORE_FrameRef> guest; // outermost first
  static uint64_t sentinel(size_t j, size_t i) { return 0xAAAA0000u + j * 16 + i; }
  Chain(RW & w, size_t frames, size_t slot_count = 3, size_t extra_above = 0,
      size_t entered_with = 1)
      : st(frames), n(frames), slots(slot_count) {
    auto push = [&](uint64_t fn, size_t j) {
      GRCORE_FrameRef f;
      EXPECT_EQ(grcore_stack_push(w.stack, w.engine, slots, &f), GRCORE_OK);
      for (size_t i = 0; i < slots; i++) {
        grcore_stack_slot_set(w.stack, f, i, sentinel(j, i));
      }
      grcore_stack_set_identity(w.stack, f, GRCORE_PollIdentity{fn, 0, 0});
      guest.push_back(f);
    };
    size_t j = 0;
    for (; j < entered_with; j++) {
      push(100 + (n - 1 - j), j);
    }
    rec = enter(w.stack, GRCORE_ACTIVATION_JIT);
    for (; j < n; j++) {
      push(100 + (n - 1 - j), j);
    }
    for (size_t e = 0; e < extra_above; e++, j++) {
      push(999, j);
    }
    std::vector<uintptr_t> bases = st.build(w.code, 0, n, 0, kOutside);
    EXPECT_EQ(grcore_activation_set_compiled(w.stack, rec, bases[0], w.code.at(0)),
        GRCORE_OK);
  }
  uint64_t slot(GRCORE_Stack * s, size_t j, size_t i) const {
    uint64_t v = 0;
    EXPECT_EQ(grcore_stack_slot_get(s, guest[j], i, &v), GRCORE_OK);
    return v;
  }
  /* Whether every guest slot still holds its sentinel: nothing was written. */
  bool untouched(GRCORE_Stack * s) const {
    for (size_t j = 0; j < guest.size(); j++) {
      for (size_t i = 0; i < slots; i++) {
        if (slot(s, j, i) != sentinel(j, i)) {
          return false;
        }
      }
    }
    return true;
  }
};

} // namespace

TEST(ChainRebuild, EveryFrameOfAFiftyDeepRunIsRebuiltIntoItsOwnGuestFrame) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 50);
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 50u);
  for (size_t j = 0; j < 50; j++) {
    SCOPED_TRACE(j);
    size_t d = 49 - j; // depth from the innermost
    EXPECT_EQ(c.slot(w.stack, j, 0), HandStack::ref_of(d));
    EXPECT_EQ(c.slot(w.stack, j, 1), HandStack::trap_of(d)) << "raw words are copied as they are";
    EXPECT_EQ(c.slot(w.stack, j, 2), 7 + d);
  }
  // The frames are rebuilt, so the record carries none: a walk finds nothing.
  GRCORE_ActivationInfo info;
  ASSERT_EQ(grcore_activation_info(w.stack, c.rec, &info), GRCORE_OK);
  EXPECT_EQ(info.frame_base, 0u);
  EXPECT_EQ(info.return_address, 0u);
  GRCORE_CompiledWalk walk;
  GRCORE_CompiledFrame f;
  ASSERT_EQ(grcore_compiled_walk_begin(w.ctx, &walk), GRCORE_OK);
  EXPECT_EQ(grcore_compiled_walk_next(&walk, &f), GRCORE_CWALK_END);
  // The record stays open: the native frames are still on the stack.
  EXPECT_EQ(grcore_activation_count(w.stack), 1u);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, TheRebuildStartsFromTheWalkStartCellToo) {
  GRCORE_NEEDS_64BIT_FRAMES();
  // Compiled code does not set the record: it stores the cell, and the rebuild
  // starts from it.
  RW w;
  Chain c(w, 3);
  GRCORE_ActivationInfo info;
  ASSERT_EQ(grcore_activation_info(w.stack, c.rec, &info), GRCORE_OK);
  ASSERT_EQ(grcore_activation_set_compiled(w.stack, c.rec, 0, 0), GRCORE_OK);
  uintptr_t * cell = reinterpret_cast<uintptr_t *>(
      reinterpret_cast<unsigned char *>(w.ctx) + grcore_jit_layout()->walk_cell_offset);
  cell[0] = info.frame_base;
  cell[1] = info.return_address;
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 3u);
  EXPECT_EQ(cell[0], 0u);
  EXPECT_EQ(c.slot(w.stack, 0, 0), HandStack::ref_of(2));
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, AGuestFrameAboveTheInnermostCompiledFrameIsLeftAsItIs) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 4, 3, /*extra_above=*/1);
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 4u);
  for (size_t j = 0; j < 4; j++) {
    EXPECT_EQ(c.slot(w.stack, j, 0), HandStack::ref_of(3 - j));
  }
  for (size_t i = 0; i < 3; i++) {
    EXPECT_EQ(c.slot(w.stack, 4, i), Chain::sentinel(4, i)) << "the callee not yet entered";
  }
  grcore_unwind_all(w.stack, nullptr);
}

/* Slot 3 is DEAD at the site and a VALUE to the engine (alpha: odd slots). No
 * collection updated it while its frame was paired, so keeping the guest
 * frame's word would hand the collector a reference that may have moved. */
TEST(ChainRebuild, ADeadLocationTheEngineCallsAValueIsNulledNotKept) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w(GRCORE_REPR_BITS, false, /*dead_slot=*/true);
  Chain c(w, 5, /*slot_count=*/4);
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  for (size_t j = 0; j < 5; j++) {
    EXPECT_EQ(c.slot(w.stack, j, 0), HandStack::ref_of(4 - j));
    EXPECT_EQ(c.slot(w.stack, j, 3), 0u) << "a stale VALUE is nulled";
  }
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, NoCompiledStateRebuildsNothingAndSucceeds) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  size_t rebuilt = 99;
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 0u);
  EXPECT_EQ(grcore_compiled_rebuild(nullptr, nullptr, SIZE_MAX, nullptr), GRCORE_ERR_INVALID);
}

TEST(ChainRebuild, AnUnwindRebuildsOnlyTheFramesThatSurviveIt) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 10);
  size_t rebuilt = 0;
  // The ten guest frames are indexed from the outermost: keeping four means the
  // outer four are rebuilt and the inner six, which an unwind pops, are not.
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, 4, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 4u);
  for (size_t j = 0; j < 10; j++) {
    if (j < 4) {
      EXPECT_EQ(c.slot(w.stack, j, 0), HandStack::ref_of(9 - j)) << j;
    } else {
      for (size_t i = 0; i < 3; i++) {
        EXPECT_EQ(c.slot(w.stack, j, i), Chain::sentinel(j, i)) << j << "," << i;
      }
    }
  }
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, ConvertingLocationsAreConvertedInOnePieceFromTheReservation) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w(GRCORE_REPR_I32, /*use_conv=*/true);
  Chain c(w, 50);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 50, &res), GRCORE_OK);
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, res, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 50u);
  EXPECT_EQ(w.log.converts, 50);
  for (size_t j = 0; j < 50; j++) {
    size_t d = 49 - j;
    EXPECT_EQ(c.slot(w.stack, j, 2), (uint64_t{1} << kConvTagShift) | (7 + d)) << j;
    EXPECT_EQ(c.slot(w.stack, j, 0), HandStack::ref_of(d));
  }
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, AReservationOneCellShortIsRefusedUpFrontAndNothingIsWritten) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w(GRCORE_REPR_I32, true);
  Chain c(w, 50);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 49, &res), GRCORE_OK);
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, res, SIZE_MAX, nullptr), GRCORE_ERR_INVALID);
  EXPECT_TRUE(c.untouched(w.stack));
  EXPECT_EQ(w.log.converts, 0);
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_ERR_INVALID);
  EXPECT_TRUE(c.untouched(w.stack));
  // The walk is still there to be rebuilt once the reservation is made good.
  ASSERT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 1), GRCORE_OK);
  EXPECT_EQ(grcore_deopt_reservation_capacity(res), 50u);
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, res, SIZE_MAX, nullptr), GRCORE_OK);
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, AnEngineThatCannotConvertRefusesTheChainBeforeWritingAnything) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w(GRCORE_REPR_I32, /*use_conv=*/false);
  Chain c(w, 6);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 6, &res), GRCORE_OK);
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, res, SIZE_MAX, nullptr), GRCORE_ERR_UNSUPPORTED);
  EXPECT_TRUE(c.untouched(w.stack));
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, EveryMismatchBetweenTheChainAndTheGuestStackIsRefusedAndWritesNothing) {
  GRCORE_NEEDS_64BIT_FRAMES();
  struct Case {
    const char * name;
    std::function<void(RW &, Chain &)> mutate;
    GRCORE_Result expect;
  };
  const Case cases[] = {
      {"a guest frame of another function",
          [](RW & w, Chain & c) {
            grcore_stack_set_identity(w.stack, c.guest[2], GRCORE_PollIdentity{12345, 0, 0});
          },
          GRCORE_ERR_INVALID},
      {"the chain ends in a corrupt return word",
          [](RW &, Chain & c) { c.st.words[2 * 8 + 7] = kOutside; },
          GRCORE_ERR_CORRUPT},
      {"the last frame has no marker",
          [](RW &, Chain & c) { c.st.words[5 * 8 + 6] = 0; },
          GRCORE_ERR_CORRUPT},
  };
  for (const Case & k : cases) {
    SCOPED_TRACE(k.name);
    RW w;
    Chain c(w, 6);
    k.mutate(w, c);
    EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), k.expect);
    // Only what the mutation itself changed may differ from the sentinels.
    for (size_t j = 0; j < 6; j++) {
      for (size_t i = 0; i < 3; i++) {
        EXPECT_EQ(c.slot(w.stack, j, i), Chain::sentinel(j, i)) << j << "," << i;
      }
    }
    GRCORE_ActivationInfo info;
    ASSERT_EQ(grcore_activation_info(w.stack, c.rec, &info), GRCORE_OK);
    EXPECT_NE(info.frame_base, 0u) << "a refusal leaves the record as it was";
    grcore_unwind_all(w.stack, nullptr);
  }
}

TEST(ChainRebuild, AGuestFrameWithTheWrongSlotCountIsRefused) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 4, /*slot_count=*/2); // the frame state describes three
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_ERR_INVALID);
  EXPECT_TRUE(c.untouched(w.stack));
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, AGuestFrameWithTheWrongGuestFunctionIsRefused) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 4);
  w.code.sites[0].guest_function = 999;
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr),
      GRCORE_ERR_INVALID);
  EXPECT_TRUE(c.untouched(w.stack));
  grcore_unwind_all(w.stack, nullptr);
}

/* An engine whose guest function ids are not the low bits of its poll
 * functions sets the id itself. The rebuild records each compiled frame's poll
 * position; it must not replace the id the frame was paired by. */
TEST(ChainRebuild, TheRebuildKeepsThePairingIdTheEngineSet) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w(GRCORE_REPR_BITS, false, false, nullptr, /*foreign_identity=*/true);
  Chain c(w, 4);
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  for (size_t j = 0; j < 4; j++) {
    const size_t depth = 3 - j; // the compiled frame's site
    GRCORE_PollIdentity id = {};
    ASSERT_EQ(grcore_stack_identity(w.stack, c.guest[j], &id), GRCORE_OK);
    EXPECT_EQ(id.function, UINT64_C(0x5000) << 32 | (7000 + depth))
        << "the poll position is the compiled frame's";
    uint32_t pairing = 0;
    ASSERT_EQ(grcore_stack_guest_function(w.stack, c.guest[j], &pairing), GRCORE_OK);
    EXPECT_EQ(pairing, 100 + depth) << "the pairing id is still the engine's";
  }
  uint32_t out = 0;
  EXPECT_EQ(grcore_stack_guest_function(w.stack, c.guest[0], nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_guest_function(w.stack, GRCORE_FrameRef{}, &out), GRCORE_ERR_INVALID);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, ModuleQualifiedPollIdentityPairsByGuestFunction) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 4);
  const uint64_t qualified = (UINT64_C(0x12345678) << 32) | 100u;
  ASSERT_EQ(grcore_stack_set_identity(w.stack, c.guest.back(),
      GRCORE_PollIdentity{qualified, 7, 0}), GRCORE_OK);
  ASSERT_EQ(grcore_stack_set_guest_function(w.stack, c.guest.back(), 100),
      GRCORE_OK);

  // The frame pairs with its compiled frame by guest function, not by the
  // whole identity, so the rebuild is not refused; it then takes the compiled
  // frame's identity (site 0's here; an engine's sites carry the qualified one).
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr),
      GRCORE_OK);
  GRCORE_PollIdentity restored = {};
  ASSERT_EQ(grcore_stack_identity(w.stack, c.guest.back(), &restored),
      GRCORE_OK);
  EXPECT_EQ(restored.function, 100u);
  EXPECT_EQ(restored.offset, 0u);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, EveryRebuiltFrameTakesItsCompiledFramesIdentity) {
  GRCORE_NEEDS_64BIT_FRAMES();
  // A guest frame keeps the identity it was pushed with until something sets
  // it; the interpreter that resumes a rebuilt frame reads it before it polls
  // (a caller waiting under its callee, the innermost frame at a named exit).
  // So the rebuild sets it, for every engine: a caller's is its call site, the
  // innermost frame's its exit site. Frames an unwind is about to pop are not
  // rebuilt and keep theirs.
  RW w;
  Chain c(w, 6);
  for (size_t j = 0; j < 6; j++) {
    ASSERT_EQ(grcore_stack_set_identity(w.stack, c.guest[j],
        GRCORE_PollIdentity{100 + (5 - j), 999, 0}), GRCORE_OK);
  }
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, 4, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 4u);
  for (size_t j = 0; j < 6; j++) {
    SCOPED_TRACE(j);
    const size_t d = 5 - j; // depth from the innermost, and the site
    GRCORE_PollIdentity id = {};
    ASSERT_EQ(grcore_stack_identity(w.stack, c.guest[j], &id), GRCORE_OK);
    EXPECT_EQ(id.function, 100 + d);
    EXPECT_EQ(id.offset, j < 4 ? d : 999u);
  }
  grcore_unwind_all(w.stack, nullptr);

  RW all;
  Chain whole(all, 3);
  for (size_t j = 0; j < 3; j++) {
    ASSERT_EQ(grcore_stack_set_identity(all.stack, whole.guest[j],
        GRCORE_PollIdentity{100 + (2 - j), 999, 0}), GRCORE_OK);
  }
  ASSERT_EQ(grcore_compiled_rebuild(all.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  GRCORE_PollIdentity innermost = {};
  ASSERT_EQ(grcore_stack_identity(all.stack, whole.guest.back(), &innermost), GRCORE_OK);
  EXPECT_EQ(innermost.offset, 0u) << "the innermost frame takes its exit site too";
  grcore_unwind_all(all.stack, nullptr);
}

TEST(ChainRebuild, ARecordEnteredWithNoGuestFrameHasNothingToRebuildInto) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  HandStack st(3);
  std::vector<uintptr_t> bases = st.build(w.code, 0, 3, 0, kOutside);
  GRCORE_ActivationRef rec = enter(w.stack, GRCORE_ACTIVATION_JIT);
  ASSERT_EQ(grcore_activation_set_compiled(w.stack, rec, bases[0], w.code.at(0)), GRCORE_OK);
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_activation_leave(w.stack, rec), GRCORE_OK);
}

TEST(ChainRebuild, ARebuiltJitRecordMayBeLeftWithItsGuestFramesStillOnTheStack) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 5);
  // Before the rebuild the stack must be as it was at entry, as always.
  EXPECT_EQ(grcore_activation_leave(w.stack, c.rec), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  // The compiled frames only return now; the guest frames stay for the
  // interpreter, so the record is left with four of them above its base.
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 5u);
  EXPECT_EQ(grcore_activation_leave(w.stack, c.rec), GRCORE_OK);
  EXPECT_EQ(grcore_activation_count(w.stack), 0u);
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 5u);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, ARecordEnteredWhereARebuiltOneWasLeftKeepsTheStrictRule) {
  GRCORE_NEEDS_64BIT_FRAMES();
  // The rebuilt record's slot is reused by the next entry: the new record has
  // not been rebuilt, so frames pushed inside it must be popped before it is
  // left, exactly as for any record.
  RW w;
  Chain c(w, 5);
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  ASSERT_EQ(grcore_activation_leave(w.stack, c.rec), GRCORE_OK);
  GRCORE_ActivationRef fresh = enter(w.stack, GRCORE_ACTIVATION_JIT);
  GRCORE_FrameRef f;
  ASSERT_EQ(grcore_stack_push(w.stack, w.engine, 1, &f), GRCORE_OK);
  EXPECT_EQ(grcore_activation_leave(w.stack, fresh), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_stack_pop(w.stack), GRCORE_OK);
  EXPECT_EQ(grcore_activation_leave(w.stack, fresh), GRCORE_OK);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, ARebuiltRecordStillRefusesToBeLeftWithFewerFramesThanItBeganWith) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 3);
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_OK);
  // The interpreter popped the entry function's own guest frame: the record
  // began with one, and none is left.
  while (grcore_stack_frame_count(w.stack) > 0) {
    ASSERT_EQ(grcore_stack_pop(w.stack), GRCORE_OK);
  }
  EXPECT_EQ(grcore_activation_leave(w.stack, c.rec), GRCORE_ERR_INVALID);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, ARecordWhoseRebuildWasRefusedIsNotRebuiltAndKeepsTheStrictRule) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  Chain c(w, 4, 3);
  c.st.words[3 * 8 + 6] = 0; // a broken chain: the rebuild is refused
  EXPECT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, nullptr), GRCORE_ERR_CORRUPT);
  EXPECT_EQ(grcore_activation_leave(w.stack, c.rec), GRCORE_ERR_INVALID);
  grcore_unwind_all(w.stack, nullptr);
}

TEST(ChainRebuild, OnlyTheInnermostRunIsRebuiltAndTheOneUnderANativeIsKept) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  // An outer run of three over a native and then an inner run of two.
  HandStack st(5);
  auto push = [&](uint64_t fn) {
    GRCORE_FrameRef f;
    EXPECT_EQ(grcore_stack_push(w.stack, w.engine, 3, &f), GRCORE_OK);
    grcore_stack_slot_set(w.stack, f, 0, 5);
    grcore_stack_set_identity(w.stack, f, GRCORE_PollIdentity{fn, 0, 0});
    return f;
  };
  push(104);
  GRCORE_ActivationRef a = enter(w.stack, GRCORE_ACTIVATION_JIT);
  push(103);
  push(102); // the outer run's three: 104, 103, 102 over sites 4..2? built below
  std::vector<uintptr_t> outer = st.build(w.code, 16, 3, 2, kOutside);
  ASSERT_EQ(grcore_activation_set_compiled(w.stack, a, outer[0], w.code.at(2)), GRCORE_OK);
  GRCORE_ActivationRef n = enter(w.stack, GRCORE_ACTIVATION_NATIVE);
  GRCORE_FrameRef g0 = push(101);
  GRCORE_ActivationRef b = enter(w.stack, GRCORE_ACTIVATION_JIT);
  push(100);
  std::vector<uintptr_t> inner = st.build(w.code, 0, 2, 0, kOutside);
  ASSERT_EQ(grcore_activation_set_compiled(w.stack, b, inner[0], w.code.at(0)), GRCORE_OK);
  (void)g0;
  size_t rebuilt = 0;
  // The inner record entered with five guest frames: its run's outermost frame
  // (function 101) is guest frame 4, and its innermost (100) guest frame 5.
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, nullptr, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 2u);
  GRCORE_ActivationInfo info;
  ASSERT_EQ(grcore_activation_info(w.stack, b, &info), GRCORE_OK);
  EXPECT_EQ(info.frame_base, 0u);
  ASSERT_EQ(grcore_activation_info(w.stack, a, &info), GRCORE_OK);
  EXPECT_EQ(info.frame_base, outer[0]) << "the run under the native is kept";
  grcore_unwind_all(w.stack, nullptr);
  (void)n;
}

TEST(ReservationExtend, EachCallExtendsByTheCalleesMaximumAndGivesItBack) {
  GRCORE_NEEDS_64BIT_FRAMES();
  RW w;
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 2, &res), GRCORE_OK);
  EXPECT_EQ(grcore_deopt_reservation_capacity(res), 2u);
  for (size_t depth = 1; depth <= 50; depth++) {
    ASSERT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 3), GRCORE_OK);
    EXPECT_EQ(grcore_deopt_reservation_capacity(res), 2 + 3 * depth);
  }
  for (size_t depth = 50; depth > 0; depth--) {
    grcore_deopt_reservation_retract(res, 3);
    EXPECT_EQ(grcore_deopt_reservation_capacity(res), 2 + 3 * (depth - 1));
  }
  // Zero is accepted; retracting more than was added stops at zero; NULL is
  // ignored.
  EXPECT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 0), GRCORE_OK);
  grcore_deopt_reservation_retract(res, 1000);
  EXPECT_EQ(grcore_deopt_reservation_capacity(res), 0u);
  grcore_deopt_reservation_retract(nullptr, 1);
  EXPECT_EQ(grcore_deopt_reservation_extend(nullptr, res, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_deopt_reservation_extend(w.ctx, nullptr, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_deopt_reservation_extend(w.ctx, res, SIZE_MAX), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
}

TEST(ReservationExtend, ARefusedAllocationLeavesTheReservationAsItWas) {
  GRCORE_NEEDS_64BIT_FRAMES();
  TrackingAllocator tracking;
  RW w(GRCORE_REPR_BITS, false, false, &tracking.vtable);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 4, &res), GRCORE_OK);
  // The one allocation the extension makes is refused: it reports an error and
  // the capacity is what it was.
  tracking.calls = 0;
  tracking.fail_at = 1;
  GRCORE_Result r = grcore_deopt_reservation_extend(w.ctx, res, 100);
  tracking.fail_at = 0;
  EXPECT_TRUE(r == GRCORE_ERR_OOM || r == GRCORE_ERR_LIMIT) << r;
  EXPECT_EQ(grcore_deopt_reservation_capacity(res), 4u);
  ASSERT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 100), GRCORE_OK);
  EXPECT_EQ(grcore_deopt_reservation_capacity(res), 104u);
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
}

TEST(ReservationExtend, AnExtendedCellIsAGoodRootOnlyWhileARebuildIsFillingIt) {
  GRCORE_NEEDS_64BIT_FRAMES();
  // The array may move when it is extended; the collector reads only the cells a
  // rebuild is filling, and none between rebuilds.
  RW w(GRCORE_REPR_I32, true);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 1, &res), GRCORE_OK);
  ASSERT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 2000), GRCORE_OK);
  size_t seen = 0;
  GRCORE_RootVisitor v = {};
  v.user = &seen;
  v.slot = [](void * user, uint64_t *) { ++*static_cast<size_t *>(user); };
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen, 0u);
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

/* ---- The codec of a converted value waiting in a cell (RC-47) ----------- */

namespace {

const GRCORE_ValueCodec kConvEnc = {0x7, 0x3, ~uint64_t{0x7}, 0, 0};
std::vector<const GRCORE_ValueCodec *> g_cell_codecs;

/* Converts as kConv does, then asks the reservation's source for its roots, as
 * a collector at a GC point inside the conversion would. */
void observing_convert(GRCORE_Context * context, GRCORE_Representation rep,
    uint64_t raw, uint64_t * out_root) {
  conv_convert(context, rep, raw, out_root);
  GRCORE_RootVisitor v = {};
  v.user = context;
  v.slot = [](void * user, uint64_t *) {
    g_cell_codecs.push_back(
        grcore_context_root_codec(static_cast<GRCORE_Context *>(user)));
  };
  for (size_t i = 0; i < grcore_context_root_source_count(context); i++) {
    const GRCORE_RootSource * source = nullptr;
    void * value = nullptr;
    ASSERT_EQ(grcore_context_root_source(context, i, &source, &value), GRCORE_OK);
    if (std::string(source->name) == "runtime-core.deopt-reservation") {
      source->enumerate(context, value, &v);
      EXPECT_EQ(grcore_context_root_codec(context), nullptr);
    }
  }
}

const GRCORE_EngineDescriptor * coded_converter() {
  static GRCORE_EngineDescriptor d = kConv;
  d.convert = observing_convert;
  d.codec = &kConvEnc;
  return &d;
}

} // namespace

TEST(ChainRebuild, ACellAwaitingItsSlotIsReportedUnderItsFramesEnginesCodec) {
  GRCORE_NEEDS_64BIT_FRAMES();
  CodeHolder held(false);
  held.code.state[2].representation = GRCORE_REPR_I32;
  ConvLog log;
  g_conv = &log;
  g_cell_codecs.clear();
  StackWorld w;
  GRCORE_EngineId id = 0;
  ASSERT_EQ(grcore_engine_register(w.ctx, coded_converter(), &id), GRCORE_OK);
  ASSERT_EQ(held.code.add_to(w.ctx, id), GRCORE_OK);
  GRCORE_DeoptReservation * res = nullptr;
  ASSERT_EQ(grcore_deopt_reserve(w.ctx, 1, &res), GRCORE_OK);
  ASSERT_EQ(grcore_deopt_reservation_extend(w.ctx, res, 2), GRCORE_OK);
  HandStack st(3);
  std::vector<GRCORE_FrameRef> guest(3);
  GRCORE_ActivationRef rec = {};
  for (size_t j = 0; j < 3; j++) {
    ASSERT_EQ(grcore_stack_push(w.stack, id, 3, &guest[j]), GRCORE_OK);
    grcore_stack_set_identity(
        w.stack, guest[j], GRCORE_PollIdentity{100 + (2 - j), 0, 0});
    if (j == 0) { // the frame the compiled code was entered from
      rec = enter(w.stack, GRCORE_ACTIVATION_JIT);
    }
  }
  std::vector<uintptr_t> bases = st.build(held.code, 0, 3, 0, kOutside);
  ASSERT_EQ(grcore_activation_set_compiled(
                w.stack, rec, bases[0], held.code.at(0)),
      GRCORE_OK);
  size_t rebuilt = 0;
  ASSERT_EQ(grcore_compiled_rebuild(w.ctx, res, SIZE_MAX, &rebuilt), GRCORE_OK);
  EXPECT_EQ(rebuilt, 3u);
  // Three conversions, each seeing all three cells live.
  ASSERT_EQ(g_cell_codecs.size(), 9u);
  for (size_t i = 0; i < g_cell_codecs.size(); i++) {
    EXPECT_EQ(g_cell_codecs[i], &kConvEnc) << i;
  }
  // The one-frame rebuild fills cells too.
  g_cell_codecs.clear();
  const GRCORE_CodeSite * site = &held.code.sites[0];
  std::vector<uint64_t> slots(site->frame_state_count);
  ASSERT_EQ(grcore_deopt_rebuild(w.ctx, id, site,
                reinterpret_cast<const void *>(bases[0]), res, slots.data(),
                slots.size()),
      GRCORE_OK);
  EXPECT_EQ(g_cell_codecs,
      std::vector<const GRCORE_ValueCodec *>{&kConvEnc});
  ASSERT_EQ(grcore_deopt_release(w.ctx, res), GRCORE_OK);
  grcore_unwind_all(w.stack, nullptr);
  g_conv = nullptr;
}
