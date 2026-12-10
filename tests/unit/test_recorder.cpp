/**
 * @file
 *
 * Record and replay (RC-16, RC-36, RC-37): a recorded run with host calls,
 * requests and a pause replays to the same output and the same position at
 * every poll without running the host; divergences, the stamp and the
 * container's refusals.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/recorder.h>
#include <ghoti.io/runtime-core/b/seeds.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kHostTag = 7;
const char kEngine[] = "test-engine";
const unsigned char kIdentity[] = {1, 2, 3};

const GRCORE_Key kEngineKey = GRCORE_KEY_INIT("test.engine-records", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
// The same length as kEngineKey's name, and another name.
const GRCORE_Key kOtherEngineKey = GRCORE_KEY_INIT("test.engine-recordz", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
/* A DECIDE handler that counts the polls it is asked at: a slow poll. */
void count_polls(GRCORE_Context *, void * value, GRCORE_PollCall *) {
  ++*static_cast<int *>(value);
}
const GRCORE_Key kCounter = GRCORE_KEY_INIT("test.counter", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_DECIDE, nullptr, count_polls, nullptr, nullptr, nullptr, nullptr);
const GRCORE_Key kUnnamedKey = GRCORE_KEY_INIT(nullptr, GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

const GRCORE_Key kKinds = GRCORE_KEY_INIT("test.kinds", GRCORE_CARDINALITY_MANY,
    GRCORE_PHASE_NONE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

/* A handler that, at a poll, notes which of the test's keyed kinds are
 * pending and clears them: what a service observes of its requests. */
struct Seen {
  GRCORE_RequestKind word_kind = 0;
  GRCORE_RequestKind overflow_kind = 0;
  std::vector<std::string> log;
};
void observe_kinds(GRCORE_Context * ctx, void * value, GRCORE_PollCall * call) {
  auto * seen = static_cast<Seen *>(value);
  for (GRCORE_RequestKind k : {seen->word_kind, seen->overflow_kind}) {
    if (grcore_pollcall_pending(call, k)) {
      seen->log.push_back(std::to_string(k) + "@" + std::to_string(grcore_context_fuel_used(ctx)));
      EXPECT_EQ(grcore_context_clear_request(ctx, k), GRCORE_OK);
    }
  }
}
const GRCORE_Key kObserver = GRCORE_KEY_INIT("test.observer", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_DECIDE, nullptr, observe_kinds, nullptr, nullptr, nullptr, nullptr);

/* A deterministic context of its own group, with the "alpha" engine and one
 * frame whose identity the program moves. */
struct DetWorld {
  GRCORE_Group * group = nullptr;
  GRCORE_Context * ctx = nullptr;
  GRCORE_EngineId alpha = 0;
  GRCORE_Stack * stack = nullptr;
  GRCORE_FrameRef frame{0};
  explicit DetWorld(bool deterministic = true, uint64_t fuel = GRCORE_UNLIMITED) {
    GRCORE_Options * o = nullptr;
    EXPECT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
    EXPECT_EQ(grcore_options_set_deterministic(o, deterministic), GRCORE_OK);
    grcore_options_set_fuel(o, fuel);
    EXPECT_EQ(grcore_group_create(nullptr, nullptr, &group), GRCORE_OK);
    EXPECT_EQ(grcore_group_seed(group, 99), GRCORE_OK);
    EXPECT_EQ(grcore_context_create(group, o, &ctx), GRCORE_OK);
    grcore_options_destroy(o);
    EXPECT_EQ(grcore_engine_register(ctx, &kAlpha, &alpha), GRCORE_OK);
    stack = grcore_context_stack(ctx);
    EXPECT_EQ(grcore_stack_push(stack, alpha, 1, &frame), GRCORE_OK);
  }
  DetWorld(const DetWorld &) = delete;
  DetWorld & operator=(const DetWorld &) = delete;
  ~DetWorld() {
    if (!grcore_context_is_owner(ctx)) {
      EXPECT_EQ(grcore_context_acquire(ctx), GRCORE_OK);
    }
    EXPECT_EQ(grcore_context_destroy(ctx), GRCORE_OK);
    EXPECT_EQ(grcore_group_destroy(group), GRCORE_OK);
  }
};

/* The program: `steps` steps, each charging fuel, moving the frame's identity
 * and polling. Every fifth step calls the host through the wrapper; the host
 * returns a value from a counter outside the guest, and on its third call
 * posts an interrupt, as a debugger would. Each slow-path outcome and the
 * position of every poll are traced. */
struct Program {
  DetWorld * w = nullptr;
  size_t steps = 40;
  size_t i = 0;
  uint64_t output = 0;
  // The host, outside the guest.
  int host_calls = 0;
  uint64_t host_counter = 1000;
  bool post_interrupt_on_third = true;
  Seen * keyed = nullptr; // when set, the second host call posts both kinds
  // What a replay's wrapper should do besides taking the log.
  bool replay_posts_interrupt = false;
  bool replay_posts_terminate = false;
  int replay_terminate_on = 0; // the replay host read that posts a terminate
  int replay_reads = 0;
  // Varies the program, for divergence tests.
  size_t skip_host_at = SIZE_MAX;
  uint32_t tag = kHostTag;
  bool engine_records = false;
  const GRCORE_Key * engine_key = &kEngineKey;
  // Steps that charge no fuel, so their polls share one fuel count and
  // differ only by identity; and a step whose poll the guest itself posts an
  // interrupt before, away from any host call.
  size_t free_from = SIZE_MAX;
  size_t free_to = 0;
  size_t post_at = SIZE_MAX;
  uint64_t offset_shift = 0;
  size_t host_pad = 0; // bytes a recording adds to each host result
  std::vector<std::string> trace;
  GRCORE_Result host_result = GRCORE_OK;

  uint64_t host() {
    ++host_calls;
    if (post_interrupt_on_third && host_calls == 3) {
      GRCORE_Port * port = nullptr;
      EXPECT_EQ(grcore_context_port(w->ctx, &port), GRCORE_OK);
      EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
      grcore_port_release(port);
    }
    if (keyed != nullptr && host_calls == 2) {
      GRCORE_Port * port = nullptr;
      EXPECT_EQ(grcore_context_port(w->ctx, &port), GRCORE_OK);
      EXPECT_EQ(grcore_port_post(port, keyed->word_kind), GRCORE_OK);
      EXPECT_EQ(grcore_port_post(port, keyed->overflow_kind), GRCORE_OK);
      grcore_port_release(port);
    }
    host_counter = host_counter * 6364136223846793005ull + 1442695040888963407ull;
    return host_counter;
  }

  // The engine's one host-call wrapper.
  bool call_host(uint64_t * out) {
    switch (grcore_context_recorder_mode(w->ctx)) {
      case GRCORE_RECORDER_REPLAY: {
        GRCORE_Port * port = nullptr;
        if (++replay_reads == replay_terminate_on) {
          replay_posts_terminate = true;
        }
        if (replay_posts_interrupt || replay_posts_terminate) {
          EXPECT_EQ(grcore_context_port(w->ctx, &port), GRCORE_OK);
        }
        if (replay_posts_interrupt) {
          EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
        }
        if (replay_posts_terminate) {
          EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
          replay_posts_terminate = false;
        }
        if (port != nullptr) {
          grcore_port_release(port);
        }
        const void * bytes = nullptr;
        size_t size = 0;
        host_result = grcore_replay_host_result(w->ctx, tag, &bytes, &size);
        if (host_result != GRCORE_OK) {
          return false;
        }
        EXPECT_EQ(size, sizeof *out);
        std::memcpy(out, bytes, sizeof *out);
        return true;
      }
      case GRCORE_RECORDER_RECORD:
        *out = host();
        if (host_pad != 0) {
          std::vector<unsigned char> padded(sizeof *out + host_pad);
          std::memcpy(padded.data(), out, sizeof *out);
          host_result = grcore_record_host_result(w->ctx, tag, padded.data(), padded.size());
        } else {
          host_result = grcore_record_host_result(w->ctx, tag, out, sizeof *out);
        }
        return true;
      default:
        *out = host();
        return true;
    }
  }

  void engine_record() {
    uint64_t v = output ^ 0x5555;
    if (grcore_context_recorder_mode(w->ctx) == GRCORE_RECORDER_RECORD) {
      EXPECT_EQ(grcore_record_engine(w->ctx, &kEngineKey, &v, sizeof v), GRCORE_OK);
    } else if (grcore_context_recorder_mode(w->ctx) == GRCORE_RECORDER_REPLAY) {
      const void * bytes = nullptr;
      size_t size = 0;
      GRCORE_Result r = grcore_replay_engine(w->ctx, engine_key, &bytes, &size);
      if (r != GRCORE_OK) {
        host_result = r;
        return;
      }
      ASSERT_EQ(size, sizeof v);
      uint64_t logged;
      std::memcpy(&logged, bytes, sizeof logged);
      EXPECT_EQ(logged, v);
    }
  }

  static GRCORE_Step entry(GRCORE_Context * ctx, void * state) {
    auto * p = static_cast<Program *>(state);
    while (p->i < p->steps) {
      size_t at = p->i++;
      grcore_context_charge_fuel(ctx, at >= p->free_from && at <= p->free_to ? 0 : 3);
      GRCORE_PollIdentity id{};
      id.function = 1;
      id.offset = at + p->offset_shift;
      EXPECT_EQ(grcore_stack_set_identity(p->w->stack, p->w->frame, id), GRCORE_OK);
      if (at % 5 == 4 && at != p->skip_host_at) {
        uint64_t v = 0;
        if (!p->call_host(&v)) {
          // A divergence in the log: the engine unwinds at its next poll.
        }
        p->output = p->output * 31 + v;
      }
      if (p->engine_records && at % 7 == 6) {
        p->engine_record();
      }
      if (at == p->post_at) {
        GRCORE_Port * port = nullptr;
        EXPECT_EQ(grcore_context_port(ctx, &port), GRCORE_OK);
        EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
        grcore_port_release(port);
      }
      GRCORE_Verdict v = GRCORE_POLL(ctx);
      if (v != GRCORE_VERDICT_CONTINUE) {
        p->trace.push_back(std::to_string(at) + (v == GRCORE_VERDICT_PAUSE ? " pause " : " unwind ") +
            std::to_string(grcore_context_fuel_used(ctx)));
        return v == GRCORE_VERDICT_PAUSE ? GRCORE_STEP_PAUSED : GRCORE_STEP_UNWOUND;
      }
      p->output = p->output * 31 + at;
    }
    return GRCORE_STEP_FINISHED;
  }

  // Runs to the end through every pause; returns the last result.
  GRCORE_Result run_all(int * pauses = nullptr) {
    GRCORE_Outcome out = GRCORE_OUTCOME_FINISHED;
    GRCORE_Result r = grcore_run(w->ctx, &Program::entry, this, &out);
    while (r == GRCORE_OK && out == GRCORE_OUTCOME_PAUSED) {
      if (pauses != nullptr) {
        ++*pauses;
      }
      GRCORE_Position pos{};
      EXPECT_EQ(grcore_context_position(w->ctx, &pos), GRCORE_OK) << "readable while paused";
      trace.push_back("paused at " + std::to_string(pos.fuel_used) + "/" +
          std::to_string(pos.offset));
      r = grcore_resume(w->ctx, &out);
    }
    return r;
  }
};

struct Log {
  std::vector<unsigned char> bytes;
};

/* Records `p` in a fresh world and returns the log and the program's state. */
Log record(Program & p, const GRCORE_RecorderLimits * limits = nullptr,
    bool expect_ok = true) {
  DetWorld w;
  p.w = &w;
  GRCORE_Recorder * rec = nullptr;
  EXPECT_EQ(grcore_recorder_create(nullptr, limits, &rec), GRCORE_OK);
  EXPECT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
  EXPECT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
  EXPECT_EQ(grcore_context_recorder_mode(w.ctx), GRCORE_RECORDER_RECORD);
  GRCORE_Result r = p.run_all();
  if (expect_ok) {
    EXPECT_EQ(r, GRCORE_OK);
  }
  const void * bytes = nullptr;
  size_t size = 0;
  EXPECT_EQ(grcore_recorder_bytes(rec, &bytes, &size), GRCORE_OK);
  Log log;
  log.bytes.assign(static_cast<const unsigned char *>(bytes),
      static_cast<const unsigned char *>(bytes) + size);
  EXPECT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
  grcore_recorder_destroy(rec);
  p.w = nullptr;
  return log;
}

GRCORE_Result attach(DetWorld & w, const Log & log, const char ** what = nullptr,
    const char * engine = kEngine, const void * identity = kIdentity,
    size_t identity_size = sizeof kIdentity, const GRCORE_RecorderLimits * limits = nullptr) {
  return grcore_context_replay(w.ctx, log.bytes.data(), log.bytes.size(), limits,
      engine, identity, identity_size, what);
}

/* Little-endian edits of a log. */
uint32_t u32_at(const Log & l, size_t at) {
  uint32_t v = 0;
  for (int i = 3; i >= 0; i--) {
    v = v << 8 | l.bytes[at + static_cast<size_t>(i)];
  }
  return v;
}

size_t prefix_end(const Log & l) {
  return 8 + 2 + 2 + 1 + l.bytes[12];
}

/* Offsets of each record's header, the stamp first. */
std::vector<size_t> records(const Log & l) {
  std::vector<size_t> at;
  size_t p = prefix_end(l);
  while (p < l.bytes.size()) {
    at.push_back(p);
    p += 6 + u32_at(l, p + 2);
  }
  return at;
}

} // namespace

TEST(Recorder, ARecordedRunReplaysToTheSameOutputWithoutTheHost) {
  Program recorded;
  Log log = record(recorded);
  EXPECT_EQ(recorded.host_calls, 8);
  ASSERT_FALSE(recorded.trace.empty()) << "the posted interrupt paused the run";

  DetWorld w;
  Program replayed;
  replayed.w = &w;
  const char * what = "unset";
  ASSERT_EQ(attach(w, log, &what), GRCORE_OK);
  EXPECT_EQ(what, nullptr);
  EXPECT_EQ(grcore_context_recorder_mode(w.ctx), GRCORE_RECORDER_REPLAY);
  ASSERT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(replayed.host_calls, 0) << "the host never ran";
  EXPECT_EQ(replayed.output, recorded.output);
  EXPECT_EQ(replayed.trace, recorded.trace) << "the same pause at the same position";
  EXPECT_EQ(grcore_context_fuel_used(w.ctx), 3u * recorded.steps);
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);
  EXPECT_FALSE(grcore_replay_divergence(w.ctx, nullptr));
}

/* Defines 70 kinds, so that kind 66 is in the overflow words, and registers
 * the observer. */
void define_kinds(DetWorld & w, Seen & seen) {
  for (int i = 0; i < 70; i++) {
    GRCORE_RequestKind k = 0;
    ASSERT_EQ(grcore_context_request_kind(w.ctx, &kKinds, &k), GRCORE_OK);
  }
  seen.word_kind = 9;
  seen.overflow_kind = 66;
  ASSERT_EQ(grcore_context_register(w.ctx, &kObserver, &seen), GRCORE_OK);
}

TEST(Recorder, KeyedRequestsInTheWordAndInTheOverflowReplay) {
  Seen seen_recorded;
  Program recorded;
  recorded.keyed = &seen_recorded;
  Log log;
  {
    DetWorld w;
    define_kinds(w, seen_recorded);
    recorded.w = &w;
    GRCORE_Recorder * rec = nullptr;
    ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
    ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
    ASSERT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
    ASSERT_EQ(recorded.run_all(), GRCORE_OK);
    const void * b = nullptr;
    size_t n = 0;
    ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
    log.bytes.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
    ASSERT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
    grcore_recorder_destroy(rec);
  }
  ASSERT_EQ(seen_recorded.log.size(), 2u) << "both kinds were seen, once";
  DetWorld w;
  Seen seen_replayed;
  define_kinds(w, seen_replayed);
  Program replayed;
  replayed.w = &w;
  replayed.keyed = &seen_replayed;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  ASSERT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(seen_replayed.log, seen_recorded.log) << "at the same fuel";
  EXPECT_EQ(replayed.trace, recorded.trace);
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);
}

TEST(Recorder, AnUnrecordedRunIsTheControl) {
  // Without the log, a run whose host returns other values computes another
  // output: the replay's equality is not a coincidence of the program.
  Program a;
  Log log = record(a);
  DetWorld w;
  Program b;
  b.w = &w;
  b.host_counter = 1;
  ASSERT_EQ(b.run_all(), GRCORE_OK);
  EXPECT_NE(b.output, a.output);
  EXPECT_EQ(b.host_calls, 8);
}

TEST(Recorder, PostsDuringAReplayAreIgnored) {
  Program recorded;
  Log log = record(recorded);
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  replayed.replay_posts_interrupt = true;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  ASSERT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(replayed.trace, recorded.trace) << "no pause but the logged one";
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);
}

TEST(Recorder, ATerminateStopsAReplayAndIsReportedAsADivergence) {
  Program recorded;
  Log log = record(recorded);
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  replayed.replay_posts_terminate = true;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
  const char * what = nullptr;
  ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
  EXPECT_STREQ(what, "the host terminated the run");
  EXPECT_LT(replayed.i, replayed.steps) << "stopped early";
}

TEST(Recorder, AFuelCeilingReplaysAsItRan) {
  // The fuel request is derived, not logged, and still pauses where it did.
  Program recorded;
  recorded.post_interrupt_on_third = false;
  Log log;
  {
    DetWorld w(true, 50);
    recorded.w = &w;
    GRCORE_Recorder * rec = nullptr;
    ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
    ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
    ASSERT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
    // Past the ceiling every poll pauses, and each resume runs one step.
    EXPECT_EQ(recorded.run_all(), GRCORE_OK);
    EXPECT_GT(recorded.trace.size(), 20u);
    const void * b = nullptr;
    size_t n = 0;
    ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
    log.bytes.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
    ASSERT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
    grcore_recorder_destroy(rec);
  }
  DetWorld w(true, 50);
  Program replayed;
  replayed.w = &w;
  replayed.post_interrupt_on_third = false;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  EXPECT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(replayed.trace, recorded.trace);
  EXPECT_EQ(replayed.i, recorded.i);
  EXPECT_EQ(replayed.output, recorded.output);
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);
}

TEST(Recorder, EngineRecordsRoundTripUnderTheirKeysName) {
  Program recorded;
  recorded.engine_records = true;
  Log log = record(recorded);
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  replayed.engine_records = true;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  ASSERT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(replayed.output, recorded.output);
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);

  // A key with no name cannot tag a record.
  DetWorld w2;
  GRCORE_Recorder * rec = nullptr;
  ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
  ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, nullptr, 0), GRCORE_OK);
  ASSERT_EQ(grcore_context_record(w2.ctx, rec), GRCORE_OK);
  uint64_t v = 1;
  EXPECT_EQ(grcore_record_engine(w2.ctx, &kUnnamedKey, &v, sizeof v), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_recorder_detach(w2.ctx), GRCORE_OK);
  grcore_recorder_destroy(rec);
}

TEST(Recorder, AProgramThatDivergesIsStoppedAndNamed) {
  Program recorded;
  Log log = record(recorded);

  {  // A host call the log does not have where it is made.
    DetWorld w;
    Program replayed;
    replayed.w = &w;
    replayed.skip_host_at = 4;
    ASSERT_EQ(attach(w, log), GRCORE_OK);
    EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
    const char * what = nullptr;
    ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
    EXPECT_STREQ(what, "a logged result was read at another position");
    EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_ERR_CORRUPT);
  }
  {  // The same call with another tag.
    DetWorld w;
    Program replayed;
    replayed.w = &w;
    replayed.tag = kHostTag + 1;
    ASSERT_EQ(attach(w, log), GRCORE_OK);
    EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
    EXPECT_EQ(replayed.host_result, GRCORE_ERR_CORRUPT);
    const char * what = nullptr;
    ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
    EXPECT_STREQ(what, "a host result was read with another tag");
  }
  {  // A run that stops early leaves records.
    DetWorld w;
    Program replayed;
    replayed.w = &w;
    replayed.steps = 12;
    ASSERT_EQ(attach(w, log), GRCORE_OK);
    ASSERT_EQ(replayed.run_all(), GRCORE_OK);
    EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_ERR_CORRUPT);
    const char * what = nullptr;
    ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
    EXPECT_STREQ(what, "the run ended with records left in the log");
  }
  {  // A run that goes on past the log.
    DetWorld w;
    Program replayed;
    replayed.w = &w;
    replayed.steps = 60;
    ASSERT_EQ(attach(w, log), GRCORE_OK);
    EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
    const char * what = nullptr;
    ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
    EXPECT_STREQ(what, "the run read past the end of the log");
  }
}

TEST(Recorder, ARequestWhosePositionIsPassedIsADivergence) {
  Program recorded;
  Log log = record(recorded);
  // Move the logged interrupt's fuel back by one charge: the run reaches a
  // poll past it.
  bool moved = false;
  for (size_t at : records(log)) {
    if (log.bytes[at] == 2) {  // REQUEST
      log.bytes[at + 6] = static_cast<unsigned char>(log.bytes[at + 6] - 1);
      moved = true;
      break;
    }
  }
  ASSERT_TRUE(moved);
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
  const char * what = nullptr;
  ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
  EXPECT_STREQ(what, "the run passed the position of a logged request");
}

TEST(Recorder, TheStampIsComparedFieldByField) {
  Program recorded;
  Log log = record(recorded);
  const char * what = nullptr;
  {
    DetWorld w;
    EXPECT_EQ(attach(w, log, &what, "other-engine"), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written by another engine");
    EXPECT_EQ(grcore_context_recorder_mode(w.ctx), GRCORE_RECORDER_OFF) << "nothing changed";
  }
  {
    DetWorld w;
    const unsigned char other[] = {1, 2, 4};
    EXPECT_EQ(attach(w, log, &what, kEngine, other, sizeof other), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written with another engine identity");
    EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, 2), GRCORE_ERR_UNSUPPORTED)
        << "a prefix of the identity is another identity";
  }
  size_t stamp = records(log).at(0) + 6;
  {
    Log other = log;
    other.bytes[stamp] ^= 1;  // the major version
    DetWorld w;
    EXPECT_EQ(attach(w, other, &what), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written by another version of runtime-core");
  }
  {
    Log other = log;
    other.bytes[stamp + 4] ^= 1;  // the patch version
    DetWorld w;
    EXPECT_EQ(attach(w, other, &what), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written by another version of runtime-core");
  }
  {
    Log other = log;
    other.bytes[stamp + 7 + 63] ^= 1;  // the last byte of the build id
    DetWorld w;
    EXPECT_EQ(attach(w, other, &what), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written by another build of runtime-core");
  }
}

TEST(Recorder, TheReaderRefusesWhatBreaksTheFormatAndWhatItCannotUse) {
  Program recorded;
  recorded.engine_records = true;
  Log log = record(recorded);
  const char * what = nullptr;
  auto refused = [&](const Log & l, GRCORE_Result want, const char * why) {
    DetWorld w;
    EXPECT_EQ(attach(w, l, &what), want) << why;
    EXPECT_EQ(grcore_context_recorder_mode(w.ctx), GRCORE_RECORDER_OFF) << why;
  };
  {
    Log l = log;
    l.bytes[0] = 'X';
    refused(l, GRCORE_ERR_FORMAT, "another magic");
  }
  {
    Log l = log;
    l.bytes[8] = 2;
    refused(l, GRCORE_ERR_UNSUPPORTED, "another kind");
    EXPECT_STREQ(what, "another kind of runtime-core container");
  }
  {
    Log l = log;
    l.bytes[10] = 2;
    refused(l, GRCORE_ERR_UNSUPPORTED, "a newer format");
    l.bytes[10] = 0;
    refused(l, GRCORE_ERR_CORRUPT, "format version zero");
  }
  std::vector<size_t> at = records(log);
  ASSERT_GE(at.size(), 4u);
  {
    Log l = log;
    l.bytes[at[1] + 1] = 2;
    refused(l, GRCORE_ERR_UNSUPPORTED, "a newer record version");
    l.bytes[at[1] + 1] = 0;
    refused(l, GRCORE_ERR_CORRUPT, "record version zero");
  }
  {
    Log l = log;
    l.bytes[at[1]] = 9;
    refused(l, GRCORE_ERR_CORRUPT, "an unknown record type");
    EXPECT_STREQ(what, "an unknown record type");
    l.bytes[at[1]] = 1;
    refused(l, GRCORE_ERR_CORRUPT, "a second stamp");
  }
  {
    Log l = log;
    l.bytes[at[0]] = 2;
    refused(l, GRCORE_ERR_CORRUPT, "no stamp first");
  }
  // Every truncation inside a record is refused; one at a record's end is a
  // shorter, well-formed log.
  for (size_t n = 0; n < log.bytes.size(); n++) {
    Log l = log;
    l.bytes.resize(n);
    bool boundary = false;
    for (size_t r = 1; r < at.size(); r++) {
      boundary = boundary || n == at[r];
    }
    DetWorld w;
    GRCORE_Result r = attach(w, l, &what);
    if (boundary) {
      EXPECT_EQ(r, GRCORE_OK) << n;
    } else {
      EXPECT_NE(r, GRCORE_OK) << n;
      EXPECT_TRUE(r == GRCORE_ERR_CORRUPT || r == GRCORE_ERR_FORMAT) << n << " " << r;
    }
  }
  {  // A length that claims more than is there.
    Log l = log;
    l.bytes[at[2] + 2] = static_cast<unsigned char>(l.bytes[at[2] + 2] + 1);
    refused(l, GRCORE_ERR_CORRUPT, "a payload that does not fit its type");
  }
}

TEST(Recorder, TheReaderHoldsToItsLimits) {
  Program recorded;
  Log log = record(recorded);
  const char * what = nullptr;
  DetWorld w;
  GRCORE_RecorderLimits small{log.bytes.size() - 1, 0, 0};
  EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, sizeof kIdentity, &small), GRCORE_ERR_LIMIT);
  EXPECT_STREQ(what, "the log is larger than its limit");
  GRCORE_RecorderLimits few{0, 0, 2};
  EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, sizeof kIdentity, &few), GRCORE_ERR_LIMIT);
  EXPECT_STREQ(what, "more records than the limit");
  GRCORE_RecorderLimits tiny{0, 20, 0};
  EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, sizeof kIdentity, &tiny), GRCORE_ERR_LIMIT);
  EXPECT_STREQ(what, "a record larger than the limit");
  GRCORE_RecorderLimits exact{log.bytes.size(), 0, records(log).size()};
  EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, sizeof kIdentity, &exact), GRCORE_OK);
}

TEST(Recorder, ARecordingAtItsLimitEndsWithoutAPartialRecord) {
  Program full;
  Log whole = record(full);
  // Room for the stamp and two host results, not the rest.
  std::vector<size_t> at = records(whole);
  size_t cap = at[3];
  GRCORE_RecorderLimits limits{cap, 0, 0};
  DetWorld w;
  Program p;
  p.w = &w;
  GRCORE_Recorder * rec = nullptr;
  ASSERT_EQ(grcore_recorder_create(nullptr, &limits, &rec), GRCORE_OK);
  ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
  ASSERT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
  EXPECT_EQ(p.run_all(), GRCORE_OK);
  EXPECT_TRUE(grcore_recorder_ended(rec));
  EXPECT_EQ(p.host_result, GRCORE_ERR_LIMIT) << "the call that did not fit was told";
  const void * b = nullptr;
  size_t n = 0;
  ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
  EXPECT_LE(n, cap);
  Log prefix;
  prefix.bytes.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
  EXPECT_EQ(prefix.bytes, std::vector<unsigned char>(whole.bytes.begin(), whole.bytes.begin() + static_cast<long>(n)))
      << "what was written is the whole log's beginning";
  ASSERT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
  grcore_recorder_destroy(rec);
  DetWorld w2;
  EXPECT_EQ(attach(w2, prefix), GRCORE_OK) << "and it is a log";
}

TEST(Recorder, OnlyAFreshDeterministicContextRecordsOrReplays) {
  Program recorded;
  Log log = record(recorded);
  GRCORE_Recorder * rec = nullptr;
  ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
  {
    DetWorld w;
    EXPECT_EQ(grcore_context_record(w.ctx, rec), GRCORE_ERR_INVALID) << "no engine identity";
  }
  ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, nullptr, 0), GRCORE_OK);
  {
    DetWorld w(false);
    EXPECT_EQ(grcore_context_record(w.ctx, rec), GRCORE_ERR_INVALID) << "not deterministic";
    EXPECT_EQ(attach(w, log), GRCORE_ERR_INVALID);
  }
  {
    DetWorld w;
    Program p;
    p.w = &w;
    p.steps = 1;
    ASSERT_EQ(p.run_all(), GRCORE_OK);
    EXPECT_EQ(grcore_context_record(w.ctx, rec), GRCORE_ERR_INVALID) << "it has run";
    EXPECT_EQ(attach(w, log), GRCORE_ERR_INVALID);
  }
  {
    DetWorld w;
    DetWorld w2;
    ASSERT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
    EXPECT_EQ(grcore_recorder_set_identity(rec, kEngine, nullptr, 0), GRCORE_ERR_INVALID)
        << "the stamp is written";
    EXPECT_EQ(grcore_context_record(w2.ctx, rec), GRCORE_ERR_INVALID) << "attached elsewhere";
    EXPECT_EQ(attach(w, log), GRCORE_ERR_INVALID) << "already recording";
    GRCORE_Snapshot * snap = nullptr;
    EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap), GRCORE_ERR_INVALID);
    ASSERT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
    EXPECT_EQ(grcore_context_recorder_mode(w.ctx), GRCORE_RECORDER_OFF);
  }
  grcore_recorder_destroy(rec);
  DetWorld w;
  GRCORE_Position pos{};
  EXPECT_EQ(grcore_context_position(w.ctx, &pos), GRCORE_ERR_INVALID) << "not readable when parked";
  EXPECT_EQ(grcore_context_position(nullptr, &pos), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_record_host_result(w.ctx, 1, nullptr, 0), GRCORE_ERR_INVALID) << "not recording";
  const void * b = nullptr;
  size_t n = 0;
  EXPECT_EQ(grcore_replay_host_result(w.ctx, 1, &b, &n), GRCORE_ERR_INVALID) << "not replaying";
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_ERR_INVALID);
}

TEST(Recorder, AContextDestroyedWhileRecordingLetsItsRecorderGo) {
  GRCORE_Recorder * rec = nullptr;
  ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
  ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, nullptr, 0), GRCORE_OK);
  {
    DetWorld w;
    ASSERT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
  }
  const void * b = nullptr;
  size_t n = 0;
  EXPECT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK) << "the log outlives the context";
  grcore_recorder_destroy(rec);
}

/* Records `p` with a counting handler registered; returns the log. */
Log record_counted(Program & p, int * count) {
  DetWorld w;
  p.w = &w;
  EXPECT_EQ(grcore_context_register(w.ctx, &kCounter, count), GRCORE_OK);
  GRCORE_Recorder * rec = nullptr;
  EXPECT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
  EXPECT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
  EXPECT_EQ(grcore_context_record(w.ctx, rec), GRCORE_OK);
  EXPECT_EQ(p.run_all(), GRCORE_OK);
  const void * b = nullptr;
  size_t n = 0;
  EXPECT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
  Log log;
  log.bytes.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
  EXPECT_EQ(grcore_context_recorder_detach(w.ctx), GRCORE_OK);
  grcore_recorder_destroy(rec);
  p.w = nullptr;
  return log;
}

TEST(Recorder, ARequestAwayFromAnyHostReadIsTakenWhereItWasAmongPollsOfOneFuel) {
  // Steps 6 to 8 charge nothing, so steps 5 to 8 poll at one fuel count; the
  // guest posts an interrupt before step 8's poll. In the replay no host
  // read comes between the last record and that poll, so only the fuel can
  // wake it; the polls of steps 5 to 7 are at the fuel and not at the
  // identity, so they must take the request neither early nor run a slow
  // poll the recording did not (the handler counts slow polls).
  Program recorded;
  recorded.post_interrupt_on_third = false;
  recorded.free_from = 6;
  recorded.free_to = 8;
  recorded.post_at = 8;
  int recorded_polls = 0;
  Log log = record_counted(recorded, &recorded_polls);
  ASSERT_EQ(recorded.trace.size(), 2u);
  EXPECT_EQ(recorded.trace[0], "8 pause 18");

  DetWorld w;
  int replayed_polls = 0;
  ASSERT_EQ(grcore_context_register(w.ctx, &kCounter, &replayed_polls), GRCORE_OK);
  Program replayed;
  replayed.w = &w;
  replayed.post_interrupt_on_third = false;
  replayed.free_from = 6;
  replayed.free_to = 8;
  replayed.post_at = 8;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  ASSERT_EQ(replayed.run_all(), GRCORE_OK);
  EXPECT_EQ(replayed.trace, recorded.trace);
  EXPECT_EQ(replayed_polls, recorded_polls) << "no slow poll the recording did not have";
  EXPECT_EQ(grcore_replay_finish(w.ctx), GRCORE_OK);

  // The same fuel at another identity is another position.
  DetWorld w2;
  Program shifted;
  shifted.w = &w2;
  shifted.post_interrupt_on_third = false;
  shifted.free_from = 6;
  shifted.free_to = 8;
  shifted.offset_shift = 100;
  ASSERT_EQ(attach(w2, log), GRCORE_OK);
  EXPECT_EQ(shifted.run_all(), GRCORE_ERR_CORRUPT);
  const char * what = nullptr;
  ASSERT_TRUE(grcore_replay_divergence(w2.ctx, &what));
  EXPECT_STREQ(what, "a logged result was read at another position");
}

TEST(Recorder, ATerminateAtALoggedRequestIsADivergence) {
  // The third host read is where the interrupt was logged: the terminate is
  // pending beside what the log delivers there.
  Program recorded;
  Log log = record(recorded);
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  replayed.replay_terminate_on = 3;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
  const char * what = nullptr;
  ASSERT_TRUE(grcore_replay_divergence(w.ctx, &what));
  EXPECT_STREQ(what, "the host terminated the run");
  EXPECT_EQ(replayed.i, 15u) << "stopped at the logged poll";
}

TEST(Recorder, NamesOfOneLengthAreStillCompared) {
  Program recorded;
  recorded.engine_records = true;
  Log log = record(recorded);
  {
    DetWorld w;
    const char * what = nullptr;
    EXPECT_EQ(attach(w, log, &what, "test-enginf"), GRCORE_ERR_UNSUPPORTED);
    EXPECT_STREQ(what, "the log was written by another engine");
  }
  DetWorld w;
  Program replayed;
  replayed.w = &w;
  replayed.engine_records = true;
  replayed.engine_key = &kOtherEngineKey;
  ASSERT_EQ(attach(w, log), GRCORE_OK);
  EXPECT_EQ(replayed.run_all(), GRCORE_ERR_CORRUPT);
  EXPECT_EQ(replayed.host_result, GRCORE_ERR_CORRUPT);
  EXPECT_TRUE(grcore_replay_divergence(w.ctx, nullptr));
}

TEST(Recorder, ALogMustBeginWithItsStamp) {
  // The stamp removed: the first record is a well-formed host result.
  Program recorded;
  Log log = record(recorded);
  std::vector<size_t> at = records(log);
  Log l = log;
  l.bytes.erase(l.bytes.begin() + static_cast<long>(at[0]), l.bytes.begin() + static_cast<long>(at[1]));
  DetWorld w;
  const char * what = nullptr;
  EXPECT_EQ(attach(w, l, &what), GRCORE_ERR_CORRUPT);
  EXPECT_STREQ(what, "the log does not begin with its stamp");
}

TEST(Recorder, TheRecordCapsAreExactAndEndARecording) {
  Program recorded;
  Log log = record(recorded);
  size_t count = records(log).size();
  DetWorld w;
  const char * what = nullptr;
  GRCORE_RecorderLimits one_short{0, 0, count - 1};
  EXPECT_EQ(attach(w, log, &what, kEngine, kIdentity, sizeof kIdentity, &one_short), GRCORE_ERR_LIMIT);
  EXPECT_STREQ(what, "more records than the limit");

  // While recording: the record count, then one record's size (the stamp's
  // payload is 88 bytes and fits; a padded host result's is 140).
  for (int which = 0; which < 2; which++) {
    GRCORE_RecorderLimits limits = which == 0 ? GRCORE_RecorderLimits{0, 0, 3}
                                              : GRCORE_RecorderLimits{0, 120, 0};
    DetWorld rw;
    Program p;
    p.w = &rw;
    p.host_pad = which == 1 ? 100 : 0;
    GRCORE_Recorder * rec = nullptr;
    ASSERT_EQ(grcore_recorder_create(nullptr, &limits, &rec), GRCORE_OK);
    ASSERT_EQ(grcore_recorder_set_identity(rec, kEngine, kIdentity, sizeof kIdentity), GRCORE_OK);
    ASSERT_EQ(grcore_context_record(rw.ctx, rec), GRCORE_OK);
    EXPECT_EQ(p.run_all(), GRCORE_OK);
    EXPECT_TRUE(grcore_recorder_ended(rec)) << which;
    EXPECT_EQ(p.host_result, GRCORE_ERR_LIMIT) << which;
    const void * b = nullptr;
    size_t n = 0;
    ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
    Log written;
    written.bytes.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
    if (which == 0) {
      EXPECT_EQ(records(written).size(), 3u);
    }
    ASSERT_EQ(grcore_context_recorder_detach(rw.ctx), GRCORE_OK);
    grcore_recorder_destroy(rec);
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
