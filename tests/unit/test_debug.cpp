/**
 * @file
 *
 * The debugger's interfaces (a/debug.h, RC-23): core finds the member and
 * calls it with the caller's arguments, and says UNSUPPORTED for one the
 * engine does not offer and INVALID when the guest state cannot be read.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/a/debug.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace {

/* What the stub engine was asked, member by member. */
struct Log {
  std::vector<std::string> calls;
  GRCORE_EngineId engine = 0;
  uint64_t a = 0, b = 0;
  size_t index = 0, scope = 0;
  GRCORE_SlotKind kind = GRCORE_SLOT_RAW;
  bool armed = false;
  std::string text;
  const GRCORE_AbstractFrame * frame = nullptr;
  const GRCORE_Context * context = nullptr;
};
Log g;

void saw(const char * what, const GRCORE_Context * c, GRCORE_EngineId e) {
  g.calls.push_back(what);
  g.context = c;
  g.engine = e;
}

GRCORE_Result stub_child_count(const GRCORE_Context * c, GRCORE_EngineId e,
    GRCORE_SlotKind kind, uint64_t value, size_t * out) {
  saw("child_count", c, e);
  g.kind = kind;
  g.a = value;
  *out = 3;
  return GRCORE_OK;
}
GRCORE_Result stub_child(const GRCORE_Context * c, GRCORE_EngineId e,
    GRCORE_SlotKind kind, uint64_t value, size_t index, GRCORE_Variable * out) {
  saw("child", c, e);
  g.kind = kind;
  g.a = value;
  g.index = index;
  *out = GRCORE_Variable{"x", GRCORE_SLOT_VALUE, value + index};
  return GRCORE_OK;
}
GRCORE_Result stub_locations(const GRCORE_Context * c, GRCORE_EngineId e,
    const char * source, uint32_t first, uint32_t last, GRCORE_BreakLocation * out,
    size_t capacity, size_t * out_count) {
  saw("breakable_locations", c, e);
  g.text = source;
  g.a = first;
  g.b = last;
  g.index = capacity;
  for (size_t i = 0; i < capacity && i < 2; i++) {
    out[i] = GRCORE_BreakLocation{7, 10 * i, first + (uint32_t)i, 1};
  }
  *out_count = 2;
  return GRCORE_OK;
}
GRCORE_Result stub_source(const GRCORE_Context * c, GRCORE_EngineId e,
    const char * source, GRCORE_DebugSource * out) {
  saw("source", c, e);
  g.text = source;
  *out = GRCORE_DebugSource{"let x = 1;", 10, 4};
  return GRCORE_OK;
}
GRCORE_Result stub_logical(const GRCORE_AbstractFrame * f, uint64_t * out) {
  saw("logical_activation", f->context, f->engine);
  g.frame = f;
  *out = 0xA51;
  return GRCORE_OK;
}
size_t stub_elided(const GRCORE_AbstractFrame * f) {
  saw("elided_frames", f->context, f->engine);
  return 2;
}
bool stub_blackboxed(const GRCORE_Context * c, GRCORE_EngineId e, uint64_t function) {
  saw("blackboxed", c, e);
  g.a = function;
  return function == 42;
}
bool stub_boundary(const GRCORE_AbstractFrame * f) {
  saw("evaluation_boundary", f->context, f->engine);
  return true;
}
GRCORE_Result stub_evaluate(GRCORE_Context * c, const GRCORE_AbstractFrame * f,
    const char * expression, size_t length, GRCORE_Variable * out) {
  saw("evaluate", c, f->engine);
  g.frame = f;
  g.text.assign(expression, length);
  *out = GRCORE_Variable{nullptr, GRCORE_SLOT_RAW, 2};
  return GRCORE_OK;
}
GRCORE_Result stub_set(GRCORE_Context * c, const GRCORE_AbstractFrame * f,
    size_t scope, size_t index, GRCORE_SlotKind kind, uint64_t value) {
  saw("set_variable", c, f->engine);
  g.scope = scope;
  g.index = index;
  g.kind = kind;
  g.a = value;
  return GRCORE_OK;
}
GRCORE_Result stub_restart(GRCORE_Context * c, const GRCORE_AbstractFrame * f) {
  saw("restart_frame", c, f->engine);
  g.frame = f;
  return GRCORE_OK;
}
GRCORE_Result stub_replace(GRCORE_Context * c, GRCORE_EngineId e,
    const char * source, const char * text, size_t length, uint64_t * out) {
  saw("replace_source", c, e);
  g.text = std::string(source) + "=" + std::string(text, length);
  *out = 5;
  return GRCORE_OK;
}
GRCORE_Result stub_arm(GRCORE_Context * c, GRCORE_EngineId e, uint64_t function,
    uint64_t offset, bool armed) {
  saw("arm_break", c, e);
  g.a = function;
  g.b = offset;
  g.armed = armed;
  return GRCORE_OK;
}
GRCORE_Result stub_watch(GRCORE_Context * c, GRCORE_EngineId e,
    GRCORE_SlotKind kind, uint64_t value, size_t index, bool armed) {
  saw("watch", c, e);
  g.kind = kind;
  g.a = value;
  g.index = index;
  g.armed = armed;
  return GRCORE_OK;
}

const GRCORE_DebugInterface kStub = GRCORE_DEBUG_INTERFACE_INIT(stub_child_count,
    stub_child, stub_locations, stub_source, stub_logical, stub_elided,
    stub_blackboxed, stub_boundary, stub_evaluate, stub_set, stub_restart,
    stub_replace, stub_arm, stub_watch);

GRCORE_EngineDescriptor with_debug(const char * name, const GRCORE_DebugInterface * d) {
  GRCORE_EngineDescriptor e = kAlpha;
  e.name = name;
  e.debug = d;
  return e;
}
const GRCORE_EngineDescriptor kDebugged = with_debug("debugged", &kStub);

/* The stub with its size cut to end just before `evaluate`: the members
 * from there on are set, and must still read as absent. */
const GRCORE_DebugInterface kShort = [] {
  GRCORE_DebugInterface d = kStub;
  d.size = offsetof(GRCORE_DebugInterface, evaluate);
  return d;
}();
const GRCORE_EngineDescriptor kShortDescriptor = with_debug("short", &kShort);

/* The stub with `child` and `watch` NULL. */
const GRCORE_DebugInterface kHoles = [] {
  GRCORE_DebugInterface d = kStub;
  d.child = nullptr;
  d.watch = nullptr;
  return d;
}();
const GRCORE_EngineDescriptor kHolesDescriptor = with_debug("holes", &kHoles);

GRCORE_Step one_frame(GRCORE_Context * c, void * state) {
  auto * engine = static_cast<GRCORE_EngineId *>(state);
  GRCORE_Stack * s = grcore_context_stack(c);
  if (grcore_stack_frame_count(s) == 0) {
    GRCORE_FrameRef ref;
    grcore_stack_push(s, *engine, 1, &ref);
    grcore_stack_slot_set(s, ref, 0, 77);
  }
  grcore_context_charge_fuel(c, 1);
  return grcore_stack_poll(c, 3, 4) == GRCORE_VERDICT_PAUSE ? GRCORE_STEP_PAUSED
                                                             : GRCORE_STEP_FINISHED;
}

/* A context with `descriptor` registered, paused in one frame of it. */
struct PausedIn : RunWorld {
  GRCORE_EngineId engine = 0;
  GRCORE_AbstractFrame frame{};
  explicit PausedIn(const GRCORE_EngineDescriptor * descriptor) : RunWorld(0) {
    EXPECT_EQ(grcore_engine_register(ctx, descriptor, &engine), GRCORE_OK);
    GRCORE_Outcome outcome;
    EXPECT_EQ(grcore_run(ctx, one_frame, &engine, &outcome), GRCORE_OK);
    EXPECT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
    GRCORE_FrameWalk walk;
    EXPECT_EQ(grcore_frame_walk_begin(ctx, &walk), GRCORE_OK);
    EXPECT_TRUE(grcore_frame_walk_next(&walk, &frame));
    g = Log{};
  }
  void finish() {
    ASSERT_EQ(grcore_context_set_fuel(ctx, GRCORE_UNLIMITED), GRCORE_OK);
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_resume(ctx, &outcome), GRCORE_OK);
    ASSERT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  }
};

/* Every call once, on `w`; the result of each, in member order. */
std::vector<int> every_call(PausedIn & w) {
  std::vector<int> r;
  size_t n = 99;
  GRCORE_Variable v{};
  GRCORE_BreakLocation loc[4]{};
  GRCORE_DebugSource src{};
  uint64_t id = 0;
  r.push_back(grcore_debug_child_count(w.ctx, w.engine, GRCORE_SLOT_VALUE, 5, &n));
  r.push_back(grcore_debug_child(w.ctx, w.engine, GRCORE_SLOT_VALUE, 5, 1, &v));
  r.push_back(grcore_debug_breakable_locations(w.ctx, w.engine, "a.js", 3, 9, loc, 4, &n));
  r.push_back(grcore_debug_source(w.ctx, w.engine, "a.js", &src));
  r.push_back(grcore_debug_logical_activation(&w.frame, &id));
  r.push_back((int)grcore_debug_elided_frames(&w.frame));
  r.push_back(grcore_debug_blackboxed(w.ctx, w.engine, 42));
  r.push_back(grcore_debug_evaluation_boundary(&w.frame));
  r.push_back(grcore_debug_evaluate(w.ctx, &w.frame, "1+1", 3, &v));
  r.push_back(grcore_debug_set_variable(w.ctx, &w.frame, 0, 1, GRCORE_SLOT_RAW, 9));
  r.push_back(grcore_debug_restart_frame(w.ctx, &w.frame));
  r.push_back(grcore_debug_replace_source(w.ctx, w.engine, "a.js", "x", 1, &id));
  r.push_back(grcore_debug_arm_break(w.ctx, w.engine, 7, 10, true));
  r.push_back(grcore_debug_watch(w.ctx, w.engine, GRCORE_SLOT_VALUE, 5, 2, true));
  return r;
}

constexpr int U = GRCORE_ERR_UNSUPPORTED;
constexpr int I = GRCORE_ERR_INVALID;

} // namespace

TEST(Debug, EveryMemberIsReachedWithTheCallersArguments) {
  PausedIn w(&kDebugged);
  EXPECT_EQ(grcore_debug_interface(w.ctx, w.engine), &kStub);
  size_t n = 0;
  ASSERT_EQ(grcore_debug_child_count(w.ctx, w.engine, GRCORE_SLOT_VALUE, 5, &n), GRCORE_OK);
  EXPECT_EQ(n, 3u);
  EXPECT_EQ(g.context, w.ctx);
  EXPECT_EQ(g.engine, w.engine);
  EXPECT_EQ(g.kind, GRCORE_SLOT_VALUE);
  EXPECT_EQ(g.a, 5u);
  GRCORE_Variable v{};
  ASSERT_EQ(grcore_debug_child(w.ctx, w.engine, GRCORE_SLOT_VALUE, 5, 2, &v), GRCORE_OK);
  EXPECT_EQ(v.value, 7u);
  EXPECT_EQ(g.index, 2u);
  GRCORE_BreakLocation loc[1]{};
  ASSERT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, "a.js", 3, 9, loc, 1, &n),
      GRCORE_OK);
  EXPECT_EQ(n, 2u) << "the count in all, past the capacity";
  EXPECT_EQ(loc[0].line, 3u);
  EXPECT_EQ(g.text, "a.js");
  EXPECT_EQ(g.a, 3u);
  EXPECT_EQ(g.b, 9u);
  EXPECT_EQ(g.index, 1u);
  GRCORE_BreakLocation room[4]{};
  ASSERT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, "a.js", 3, 9, room, 4, &n),
      GRCORE_OK);
  EXPECT_EQ(g.index, 4u) << "the capacity as the caller gave it";
  EXPECT_EQ(room[1].line, 4u);
  ASSERT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, "a.js", 3, 9, nullptr, 0, &n),
      GRCORE_OK) << "a NULL array with no capacity asks for the count";
  GRCORE_DebugSource src{};
  ASSERT_EQ(grcore_debug_source(w.ctx, w.engine, "b.js", &src), GRCORE_OK);
  EXPECT_EQ(std::string(src.text, src.length), "let x = 1;");
  EXPECT_EQ(src.version, 4u);
  EXPECT_EQ(g.text, "b.js");
  uint64_t id = 0;
  ASSERT_EQ(grcore_debug_logical_activation(&w.frame, &id), GRCORE_OK);
  EXPECT_EQ(id, 0xA51u);
  EXPECT_EQ(g.frame, &w.frame);
  EXPECT_EQ(grcore_debug_elided_frames(&w.frame), 2u);
  EXPECT_TRUE(grcore_debug_blackboxed(w.ctx, w.engine, 42));
  EXPECT_FALSE(grcore_debug_blackboxed(w.ctx, w.engine, 41));
  EXPECT_EQ(g.a, 41u);
  EXPECT_TRUE(grcore_debug_evaluation_boundary(&w.frame));
  ASSERT_EQ(grcore_debug_evaluate(w.ctx, &w.frame, "1+1;junk", 3, &v), GRCORE_OK);
  EXPECT_EQ(g.text, "1+1") << "the length bounds the expression";
  EXPECT_EQ(v.value, 2u);
  ASSERT_EQ(grcore_debug_set_variable(w.ctx, &w.frame, 4, 1, GRCORE_SLOT_VALUE, 9),
      GRCORE_OK);
  EXPECT_EQ(g.scope, 4u);
  EXPECT_EQ(g.index, 1u);
  EXPECT_EQ(g.kind, GRCORE_SLOT_VALUE);
  EXPECT_EQ(g.a, 9u);
  ASSERT_EQ(grcore_debug_restart_frame(w.ctx, &w.frame), GRCORE_OK);
  EXPECT_EQ(g.frame, &w.frame);
  ASSERT_EQ(grcore_debug_replace_source(w.ctx, w.engine, "a.js", "y=2", 3, &id), GRCORE_OK);
  EXPECT_EQ(id, 5u);
  EXPECT_EQ(g.text, "a.js=y=2");
  ASSERT_EQ(grcore_debug_arm_break(w.ctx, w.engine, 7, 10, true), GRCORE_OK);
  EXPECT_EQ(g.a, 7u);
  EXPECT_EQ(g.b, 10u);
  EXPECT_TRUE(g.armed);
  ASSERT_EQ(grcore_debug_arm_break(w.ctx, w.engine, 7, 10, false), GRCORE_OK);
  EXPECT_FALSE(g.armed);
  ASSERT_EQ(grcore_debug_watch(w.ctx, w.engine, GRCORE_SLOT_RAW, 6, 3, true), GRCORE_OK);
  EXPECT_EQ(g.kind, GRCORE_SLOT_RAW);
  EXPECT_EQ(g.a, 6u);
  EXPECT_EQ(g.index, 3u);
  EXPECT_TRUE(g.armed);
  ASSERT_EQ(grcore_debug_watch(w.ctx, w.engine, GRCORE_SLOT_RAW, 6, 3, false), GRCORE_OK);
  EXPECT_FALSE(g.armed);
  const std::vector<std::string> expected{"child_count", "child", "breakable_locations",
      "breakable_locations", "breakable_locations", "source", "logical_activation", "elided_frames",
      "blackboxed", "blackboxed", "evaluation_boundary", "evaluate", "set_variable",
      "restart_frame", "replace_source", "arm_break", "arm_break", "watch", "watch"};
  EXPECT_EQ(g.calls, expected);
  w.finish();
}

TEST(Debug, AnEngineWithNoInterfaceOffersNothing) {
  PausedIn w(&kAlpha);
  EXPECT_EQ(grcore_debug_interface(w.ctx, w.engine), nullptr);
  EXPECT_EQ(every_call(w), (std::vector<int>{U, U, U, U, U, 0, 0, 0, U, U, U, U, U, U}));
  w.finish();
}

TEST(Debug, AMemberPastTheInterfacesSizeIsAbsentEvenWhenSet) {
  PausedIn w(&kShortDescriptor);
  EXPECT_EQ(every_call(w), (std::vector<int>{0, 0, 0, 0, 0, 2, 1, 1, U, U, U, U, U, U}));
  EXPECT_EQ(g.calls.size(), 8u) << "nothing past the size was called";
  w.finish();
}

TEST(Debug, ANullMemberIsUnsupportedAndTheOthersStillWork) {
  PausedIn w(&kHolesDescriptor);
  EXPECT_EQ(every_call(w), (std::vector<int>{0, U, 0, 0, 0, 2, 1, 1, 0, 0, 0, 0, 0, U}));
  w.finish();
}

TEST(Debug, NothingIsCalledUnlessTheGuestStateIsReadable) {
  PausedIn w(&kDebugged);
  w.finish(); // finished: nothing is readable
  EXPECT_EQ(every_call(w), (std::vector<int>{I, I, I, I, I, 0, 0, 0, I, I, I, I, I, I}));
  EXPECT_TRUE(g.calls.empty());
  // And while running.
  RunWorld running;
  GRCORE_EngineId e = 0;
  ASSERT_EQ(grcore_engine_register(running.ctx, &kDebugged, &e), GRCORE_OK);
  GRCORE_Result during = GRCORE_OK;
  Fn entry{[&](GRCORE_Context * c) {
    size_t n;
    during = grcore_debug_child_count(c, e, GRCORE_SLOT_VALUE, 1, &n);
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(running.ctx, fn_entry, &entry, &outcome), GRCORE_OK);
  EXPECT_EQ(during, GRCORE_ERR_INVALID);
  EXPECT_TRUE(g.calls.empty());
}

TEST(Debug, BadArgumentsAreInvalidAndReachNothing) {
  PausedIn other(&kDebugged);
  PausedIn w(&kDebugged);
  size_t n;
  GRCORE_Variable v;
  GRCORE_DebugSource src;
  uint64_t id;
  EXPECT_EQ(grcore_debug_child_count(w.ctx, w.engine + 7, GRCORE_SLOT_VALUE, 1, &n), I)
      << "an unknown engine";
  EXPECT_EQ(grcore_debug_child_count(nullptr, w.engine, GRCORE_SLOT_VALUE, 1, &n), I);
  EXPECT_EQ(grcore_debug_child_count(w.ctx, w.engine, GRCORE_SLOT_VALUE, 1, nullptr), I);
  EXPECT_EQ(grcore_debug_child(w.ctx, w.engine, GRCORE_SLOT_VALUE, 1, 0, nullptr), I);
  EXPECT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, nullptr, 1, 2, nullptr, 0, &n), I);
  EXPECT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, "a", 1, 2, nullptr, 3, &n), I);
  EXPECT_EQ(grcore_debug_breakable_locations(w.ctx, w.engine, "a", 5, 2, nullptr, 0, &n), I)
      << "lines out of order";
  EXPECT_EQ(grcore_debug_source(w.ctx, w.engine, nullptr, &src), I);
  EXPECT_EQ(grcore_debug_source(w.ctx, w.engine, "a", nullptr), I);
  EXPECT_EQ(grcore_debug_logical_activation(nullptr, &id), I);
  EXPECT_EQ(grcore_debug_logical_activation(&w.frame, nullptr), I);
  EXPECT_EQ(grcore_debug_elided_frames(nullptr), 0u);
  EXPECT_FALSE(grcore_debug_evaluation_boundary(nullptr));
  EXPECT_EQ(grcore_debug_evaluate(w.ctx, &w.frame, nullptr, 1, &v), I);
  EXPECT_EQ(grcore_debug_evaluate(w.ctx, &w.frame, "x", 1, nullptr), I);
  EXPECT_EQ(grcore_debug_evaluate(w.ctx, nullptr, "x", 1, &v), I);
  EXPECT_EQ(grcore_debug_replace_source(w.ctx, w.engine, "a", nullptr, 1, &id), I);
  EXPECT_EQ(grcore_debug_replace_source(w.ctx, w.engine, "a", "x", 1, nullptr), I);
  EXPECT_EQ(grcore_debug_arm_break(nullptr, w.engine, 1, 2, true), I);
  EXPECT_EQ(grcore_debug_watch(nullptr, w.engine, GRCORE_SLOT_VALUE, 1, 0, true), I);
  // A frame of another context is not this one's to change.
  EXPECT_EQ(grcore_debug_evaluate(w.ctx, &other.frame, "x", 1, &v), I);
  EXPECT_EQ(grcore_debug_set_variable(w.ctx, &other.frame, 0, 0, GRCORE_SLOT_RAW, 0), I);
  EXPECT_EQ(grcore_debug_restart_frame(w.ctx, &other.frame), I);
  EXPECT_TRUE(g.calls.empty());
  other.finish();
  w.finish();
}

TEST(Debug, RegistrationRefusesAnInterfaceThatStatesABadSize) {
  // Declared before the context, which keeps the address it registers.
  GRCORE_DebugInterface zero = kStub;
  zero.size = 0;
  GRCORE_DebugInterface odd = kStub;
  odd.size = GRCORE_DEBUG_INTERFACE_MIN_SIZE + 1;
  GRCORE_DebugInterface smallest = kStub;
  smallest.size = GRCORE_DEBUG_INTERFACE_MIN_SIZE;
  GRCORE_EngineDescriptor d = with_debug("zero", &zero);
  RunWorld w;
  GRCORE_EngineId e;
  EXPECT_EQ(grcore_engine_register(w.ctx, &d, &e), GRCORE_ERR_INVALID);
  d.debug = &odd;
  EXPECT_EQ(grcore_engine_register(w.ctx, &d, &e), GRCORE_ERR_INVALID);
  d.debug = &smallest;
  EXPECT_EQ(grcore_engine_register(w.ctx, &d, &e), GRCORE_OK);
  EXPECT_FALSE(grcore_debug_interface_valid(nullptr));
  EXPECT_TRUE(grcore_debug_interface_valid(&kStub));
  EXPECT_EQ(grcore_debug_interface(nullptr, e), nullptr);
}

TEST(Debug, ADescriptorThatEndsBeforeTheMemberHasNoInterfaceWhateverFollows) {
  // A descriptor compiled before `debug` existed: its size ends at `codec`,
  // and whatever lies past it is not read, even a pointer to a valid
  // interface.
  GRCORE_EngineDescriptor old = with_debug("old", &kStub);
  old.size = offsetof(GRCORE_EngineDescriptor, debug);
  // And a bad interface past the size does not block registration.
  GRCORE_DebugInterface zero = kStub;
  zero.size = 0;
  GRCORE_EngineDescriptor old_bad = with_debug("old-bad", &zero);
  old_bad.size = offsetof(GRCORE_EngineDescriptor, debug);
  RunWorld w;
  GRCORE_EngineId e;
  ASSERT_EQ(grcore_engine_register(w.ctx, &old, &e), GRCORE_OK);
  EXPECT_EQ(grcore_debug_interface(w.ctx, e), nullptr);
  RunWorld w2;
  EXPECT_EQ(grcore_engine_register(w2.ctx, &old_bad, &e), GRCORE_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
