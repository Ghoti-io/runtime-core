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
 * @file recorder.h
 * @stability stable
 *
 * Record and replay (RC-16, RC-36, RC-37).
 *
 * A deterministic context (::grcore_options_set_deterministic) computes the
 * same thing from the same inputs. What still differs between two runs is
 * what reaches it from outside: the requests other threads post (a timer, an
 * interrupt, a terminate) and the results of host calls. A recording context
 * writes each of them to a log with its position; a replaying context takes
 * them from the log instead, at the same positions, so the run repeats
 * exactly, without the host running.
 *
 * **Positions.** A position is the fuel used so far and the innermost guest
 * frame's poll identity (::grcore_context_position). Two polls of one run
 * never share both, provided the engine charges fuel for the work between
 * them, which every engine that counts fuel does.
 *
 * **What is logged.**
 * - *Requests*: at every poll that takes the slow path, the postable requests
 *   then pending (terminate, time, interrupt and every keyed kind). Fuel and
 *   memory are derived from the budgets and are derived again in replay.
 * - *Host results*: the bytes an engine's host-call wrapper hands to
 *   ::grcore_record_host_result; in replay ::grcore_replay_host_result returns
 *   them and the host is not called.
 * - *Engine records*: anything else an engine must repeat, tagged by one of
 *   its keys (::grcore_record_engine).
 *
 * **Replay.** Posts from other threads are ignored, except a terminate,
 * which always stops the run (and is then reported as a divergence). At each
 * logged position the logged requests become pending, and nothing else is.
 * A poll that passes a logged position, finds requests the log does not
 * have, or a host or engine read that does not match the next record, is a
 * divergence: the run unwinds with ::GRCORE_ERR_CORRUPT, every later poll
 * does the same, and ::grcore_replay_divergence says what happened first.
 *
 * **The stamp (RC-36).** A log begins with core's build identity, the
 * engine's name and an identity blob the engine supplies (for example the
 * options that change what it computes). A replay compares all three, byte
 * for byte, and refuses any difference as ::GRCORE_ERR_UNSUPPORTED. The build
 * identity is core's version and a digest of its sources and flags, so a log
 * is private to one build of the library.
 *
 * **The container (RC-37).** `GRCLOG\0\1`, a kind, a format version and a
 * producer, then length-prefixed records, all little-endian. A log is read
 * as hostile bytes, under limits (::GRCORE_RecorderLimits), and checked whole
 * before a replay starts: ::GRCORE_ERR_CORRUPT for bytes that break the
 * format, ::GRCORE_ERR_UNSUPPORTED for a well-formed log this build cannot
 * use (another kind, a newer version, another build).
 *
 * Both modes need a deterministic context, are chosen before its first run,
 * and refuse a context snapshot while they last (a restore would move the
 * position under the log).
 */

#ifndef GHOTI_IO_GRCORE_B_RECORDER_H
#define GHOTI_IO_GRCORE_B_RECORDER_H

#include <ghoti.io/runtime-core/macros.h>

#include <ghoti.io/runtime-core/allocator.h>
#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/key.h>
#include <ghoti.io/runtime-core/core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What a context does with its log. */
typedef enum GRCORE_RecorderMode {
  GRCORE_RECORDER_OFF = 0, ///< Neither.
  GRCORE_RECORDER_RECORD,  ///< Writes a log (::grcore_context_record).
  GRCORE_RECORDER_REPLAY   ///< Follows one (::grcore_context_replay).
} GRCORE_RecorderMode;

/**
 * @brief The caps a log is written and read under.
 *
 * Zero in a member means its default: 64 MiB of log, 16 MiB per record and
 * 16 Mi records. A recorder refuses a record past a cap with
 * ::GRCORE_ERR_LIMIT and ends; a reader refuses a log past one the same way.
 */
typedef struct GRCORE_RecorderLimits {
  uint64_t log_bytes;    ///< The whole log, prefix included.
  uint64_t record_bytes; ///< One record's payload.
  uint64_t records;      ///< Records, the stamp included.
} GRCORE_RecorderLimits;

/**
 * @brief Where a run is: the fuel used and the innermost guest frame's poll
 *   identity, member for member (the frame protocol's `GRCORE_PollIdentity`),
 *   all zero when there is no guest frame.
 */
typedef struct GRCORE_Position {
  uint64_t fuel_used; ///< ::grcore_context_fuel_used.
  uint64_t function;  ///< The frame's function.
  uint64_t offset;    ///< Where in it.
  uint32_t engine;    ///< The frame's engine namespace.
} GRCORE_Position;

/** @brief A log being written. */
typedef struct GRCORE_Recorder GRCORE_Recorder;

/**
 * @brief Makes a recorder.
 *
 * Its memory comes from `allocator`, not from a context's meter, so
 * recording changes nothing a guest can observe about memory.
 *
 * @param allocator Where the log lives; NULL for ::grcore_allocator_default.
 * @param limits The caps; NULL for the defaults.
 * @param out_recorder Receives it. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL out-parameter;
 *   ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_recorder_create(
    const GRCORE_Allocator * allocator, const GRCORE_RecorderLimits * limits,
    GRCORE_Recorder ** out_recorder);

/**
 * @brief Frees a recorder. It must not be attached to a context.
 *
 * @param recorder The recorder; NULL does nothing.
 */
GRCORE_API void grcore_recorder_destroy(GRCORE_Recorder * recorder);

/**
 * @brief Sets the engine's part of the stamp: its name and an identity blob.
 *
 * Allowed until the recorder is attached. A replay of the log must supply
 * the same two, byte for byte.
 *
 * @param recorder The recorder.
 * @param engine The engine's name; not NULL, at most 255 bytes.
 * @param identity The blob; may be NULL when `size` is zero.
 * @param size Its size, at most 65535 bytes.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a bad argument or an attached
 *   recorder; ::GRCORE_ERR_OOM.
 */
GRCORE_API GRCORE_Result grcore_recorder_set_identity(GRCORE_Recorder * recorder,
    const char * engine, const void * identity, size_t size);

/**
 * @brief The log written so far: a complete log after every record.
 *
 * @param recorder The recorder.
 * @param out_bytes Receives the bytes, valid until the next record or the
 *   recorder's destruction.
 * @param out_size Receives their count.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a NULL argument or a recorder
 *   that has written nothing yet (it writes its prefix and stamp when it is
 *   attached).
 */
GRCORE_API GRCORE_Result grcore_recorder_bytes(const GRCORE_Recorder * recorder,
    const void ** out_bytes, size_t * out_size);

/**
 * @brief Whether the recording ended early: a record met a cap or the
 *   allocator failed. The log then stops where it stopped, and a replay of it
 *   diverges there.
 *
 * @param recorder The recorder.
 * @return True when it ended; false otherwise or for NULL.
 */
GRCORE_API bool grcore_recorder_ended(const GRCORE_Recorder * recorder);

/**
 * @brief Starts recording a context into `recorder`.
 *
 * Writes the log's prefix and stamp. The recorder must outlive the
 * recording: it ends at ::grcore_context_recorder_detach or the context's
 * destruction.
 *
 * @param context A deterministic context that has never run, owned by the
 *   calling thread.
 * @param recorder A recorder attached to no other context.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for anything else, including a
 *   context already recording or replaying, or a recorder with no engine
 *   identity set; ::GRCORE_ERR_LIMIT or ::GRCORE_ERR_OOM when the stamp does
 *   not fit.
 */
GRCORE_API GRCORE_Result grcore_context_record(
    GRCORE_Context * context, GRCORE_Recorder * recorder);

/**
 * @brief Starts replaying `log` in a context.
 *
 * The whole log is checked first, against `limits`, and its stamp against
 * this build and the engine's name and identity; nothing changes unless it
 * is accepted. The bytes stay the caller's and must outlive the replay.
 *
 * @param context A deterministic context that has never run, owned by the
 *   calling thread.
 * @param log The log's bytes.
 * @param size Their count.
 * @param limits The caps to read under; NULL for the defaults.
 * @param engine The replaying engine's name.
 * @param identity Its identity blob; may be NULL when `identity_size` is 0.
 * @param identity_size Its size.
 * @param out_what Receives, when the log is refused, a static string naming
 *   what was refused; may be NULL.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID for a bad argument or context;
 *   ::GRCORE_ERR_CORRUPT for bytes that break the format;
 *   ::GRCORE_ERR_UNSUPPORTED for a well-formed log this build or engine
 *   cannot use; ::GRCORE_ERR_LIMIT for a log past a cap.
 */
GRCORE_API GRCORE_Result grcore_context_replay(GRCORE_Context * context,
    const void * log, size_t size, const GRCORE_RecorderLimits * limits,
    const char * engine, const void * identity, size_t identity_size,
    const char ** out_what);

/**
 * @brief Stops recording or replaying. A replay's unused records are not
 *   checked; ::grcore_replay_finish does that.
 *
 * @param context A context owned by the calling thread and not running.
 * @return ::GRCORE_OK, also when there was nothing to stop;
 *   ::GRCORE_ERR_INVALID otherwise.
 */
GRCORE_API GRCORE_Result grcore_context_recorder_detach(GRCORE_Context * context);

/**
 * @brief The context's mode.
 *
 * @param context The context.
 * @return Its mode; ::GRCORE_RECORDER_OFF for NULL.
 */
GRCORE_API GRCORE_RecorderMode grcore_context_recorder_mode(
    const GRCORE_Context * context);

/**
 * @brief Where the run is.
 *
 * Readable whenever the guest state is readable: at a poll and while paused.
 *
 * @param context The context.
 * @param out_position Receives the position; the identity is zero with no
 *   guest frame. Written only on success.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID otherwise.
 */
GRCORE_API GRCORE_Result grcore_context_position(
    const GRCORE_Context * context, GRCORE_Position * out_position);

/**
 * @brief Logs a host call's result. An engine's host-call wrapper calls it
 *   after the host returns, while recording.
 *
 * @param context The recording context, on its owner's thread.
 * @param tag What the engine calls this kind of result; replay compares it.
 * @param bytes The result's bytes; may be NULL when `size` is zero.
 * @param size Their count.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID when the context is not
 *   recording; ::GRCORE_ERR_LIMIT or ::GRCORE_ERR_OOM, which end the
 *   recording.
 */
GRCORE_API GRCORE_Result grcore_record_host_result(GRCORE_Context * context,
    uint32_t tag, const void * bytes, size_t size);

/**
 * @brief Takes the next host call's result from the log, in place of calling
 *   the host.
 *
 * @param context The replaying context, on its owner's thread.
 * @param tag The tag the call was recorded with.
 * @param out_bytes Receives the logged bytes; they live as long as the log.
 * @param out_size Receives their count.
 * @return ::GRCORE_OK; ::GRCORE_ERR_INVALID when the context is not
 *   replaying; ::GRCORE_ERR_CORRUPT, a divergence, when the next record is
 *   not this call's at this position.
 */
GRCORE_API GRCORE_Result grcore_replay_host_result(GRCORE_Context * context,
    uint32_t tag, const void ** out_bytes, size_t * out_size);

/**
 * @brief Logs one of an engine's own records, tagged by `key`'s name.
 *
 * @param context The recording context, on its owner's thread.
 * @param key The engine's key; it must have a name.
 * @param bytes The record; may be NULL when `size` is zero.
 * @param size Its size.
 * @return As ::grcore_record_host_result.
 */
GRCORE_API GRCORE_Result grcore_record_engine(GRCORE_Context * context,
    const GRCORE_Key * key, const void * bytes, size_t size);

/**
 * @brief Takes the next engine record from the log.
 *
 * @param context The replaying context, on its owner's thread.
 * @param key The key it was recorded under (compared by name).
 * @param out_bytes Receives the bytes; they live as long as the log.
 * @param out_size Receives their count.
 * @return As ::grcore_replay_host_result.
 */
GRCORE_API GRCORE_Result grcore_replay_engine(GRCORE_Context * context,
    const GRCORE_Key * key, const void ** out_bytes, size_t * out_size);

/**
 * @brief Checks that a replay used its whole log.
 *
 * @param context The replaying context, owned by the caller and not running.
 * @return ::GRCORE_OK when every record was used and nothing diverged;
 *   ::GRCORE_ERR_CORRUPT, naming the divergence, otherwise;
 *   ::GRCORE_ERR_INVALID when the context is not replaying.
 */
GRCORE_API GRCORE_Result grcore_replay_finish(GRCORE_Context * context);

/**
 * @brief The first divergence of a replay.
 *
 * @param context The context.
 * @param out_what Receives a static string naming it; may be NULL.
 * @return True when the replay has diverged.
 */
GRCORE_API bool grcore_replay_divergence(
    const GRCORE_Context * context, const char ** out_what);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GRCORE_B_RECORDER_H
